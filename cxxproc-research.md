# Pesquisa e decisões do protótipo

Pesquisa em documentação primária, realizada em 13 de dezembro de 2026. Este documento descreve o código entregue, as escolhas que dependem de medição e os limites ainda abertos.

## Objetivo

Uma biblioteca pequena para executar programas, controlar seus ambientes e conversar pelos streams padrão, com uma API C++23 que possa ser reutilizada em executores de compiladores, conversores e clientes de ferramentas. Os casos comuns devem exigir poucas opções; o consumidor deve conseguir controlar os detalhes relevantes sem montar handles e descritores diretamente.

A separação escolhida é: `command` descreve a criação; `process` possui o filho e os endpoints; `communicate()` faz a troca finita de dados; `run()` combina criar e comunicar; `cxxproc.iostream` oferece adaptação opcional para código existente.

## 1. Por que o núcleo opera em bytes

A semântica dos pipes é uma sequência de bytes. Não há fronteira de mensagem, encoding ou garantia de uma linha por leitura. A biblioteca expõe `read_some(span<byte>)` e `write_some(span<const byte>)`; as transferências podem ser parciais. Uma leitura de zero bytes identifica EOF, exceto quando o próprio buffer fornecido tem tamanho zero.

Falhas usam `std::expected<T, error>`, com `error_code` e contexto da operação. O status de saída do filho é separado de um erro ao criá-lo. Um programa que retorna 17 foi executado; um executável inexistente não foi criado. A captura também separa término, truncamento, cancelamento e falha de I/O.

Fonte: [Linux pipe(7)](https://man7.org/linux/man-pages/man7/pipe.7.html).

## 2. Uma única operação precisa progredir em três canais

Enviar toda a entrada antes de ler a saída pode bloquear: o filho pode estar esperando espaço em stdout enquanto o pai espera espaço em stdin. Ler stdout até EOF antes de começar stderr também pode bloquear. O teste `duplex` foi construído para reproduzir essa dependência: o filho escreve muito nos dois outputs antes de ler qualquer input.

`communicate()` mantém os três canais ativos. O envio fecha stdin ao terminar, continua drenando stdout e stderr e recolhe o processo. Cada rodada limita o trabalho por canal para que um produtor continuamente ativo não impeça observação de timeout, stop ou do outro stream. O término do filho e EOF dos pipes são tratados como eventos separados.

Essa operação usa a thread do chamador. Não é uma API assíncrona para o consumidor. A implementação nativa consegue esperar vários eventos simultaneamente sem criar threads auxiliares por pipe. Para muitos processos simultâneos, ainda falta um contexto compartilhado de execução.

Fontes: [poll(2)](https://man7.org/linux/man-pages/man2/poll.2.html), [WaitForMultipleObjects](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitformultipleobjects).

## 3. Backend Linux

O spawn usa `posix_spawn`, com uma lista de argumentos e um `envp` construído pelo pai. A biblioteca prepara os redirecionamentos e usa file actions para posicionar os streams em 0, 1 e 2. Não há callback C++ arbitrário executado entre fork e exec.

`pipe2(O_CLOEXEC)` reduz a janela de herança involuntária; somente os endpoints do pai recebem `O_NONBLOCK`. Os endpoints do filho preservam a semântica bloqueante normalmente esperada por ferramentas de linha de comando. As fontes são mantidas acima do descritor 2, inclusive quando o pai começou com algum stdio fechado.

O backend usa extensões glibc para cwd e fechamento dos demais descritores. O baseline declarado é Linux com glibc ≥ 2.34. Portanto, a implementação não deve ser anunciada como POSIX universal. macOS, BSD e musl precisam de backends ou caminhos explicitamente testados.

Fontes: [posix_spawn(3)](https://man7.org/linux/man-pages/man3/posix_spawn.3.html), [pipe(2)](https://man7.org/linux/man-pages/man2/pipe.2.html), [adição de closefrom em glibc](https://sourceware.org/pipermail/glibc-cvs/2021q3/073654.html).

Quando disponível, um `pidfd` entra no mesmo `poll` para observar saída do processo. `eventfd` acorda o loop quando um `stop_callback` é chamado. O callback é destruído antes de fechar o descritor. Na ausência de pidfd, existe um fallback com verificação periódica de término; ele não é o caminho normal no kernel usado para validar.

Fontes: [pidfd_open(2)](https://man7.org/linux/man-pages/man2/pidfd_open.2.html), [eventfd(2)](https://man7.org/linux/man-pages/man2/eventfd.2.html).

Uma escrita em pipe fechado exige cuidado com SIGPIPE. O protótipo bloqueia o sinal na thread durante a escrita, preserva um sinal que já estava pendente, consome apenas o sinal novo associado à falha e restaura a máscara. Não instala um handler global nem altera a disposição do sinal. Há um custo por escrita; isso torna o agrupamento de pequenas inserções particularmente relevante. A implementação foi exercitada com SIGPIPE pendente e com a máscara original desbloqueada.

Fontes: [pthread_sigmask(3)](https://man7.org/linux/man-pages/man3/pthread_sigmask.3.html), [sigtimedwait(2)](https://man7.org/linux/man-pages/man2/sigtimedwait.2.html). Não repetir `close()` após EINTR em Linux: [close(2)](https://man7.org/linux/man-pages/man2/close.2.html).

## 4. Backend Windows

A decisão principal foi usar named pipes locais, criados e conectados internamente, com a ponta do pai em overlapped e a ponta do filho síncrona. `CreatePipe` não disponibiliza overlapped; a alternativa baseada em pipes anônimos e threads bloqueantes exigiria outra estratégia de cancelamento e mais threads conforme o número de canais.

O protótipo escolhe o custo de implementação de overlapped para manter espera e cancelamento em um único loop. Cada endpoint possui um evento reutilizado. Os handles dos canais, do processo e do stop cabem em uma espera pequena; IOCP não é necessário para esse escopo de um processo por `communicate()`.

Fontes: [Anonymous Pipe Operations](https://learn.microsoft.com/en-us/windows/win32/ipc/anonymous-pipe-operations), [CreateNamedPipeW](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-createnamedpipew).

Um pedido de cancelamento não encerra imediatamente a vida da operação. O código chama `CancelIoEx` e recolhe sua conclusão antes de liberar o `OVERLAPPED`, o evento ou o buffer. Se a operação terminou normalmente durante a corrida com cancelamento, a API de baixo nível devolve os bytes transferidos. A validação de compilação não comprova essas condições de corrida em runtime Windows.

Fonte: [CancelIoEx](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex).

`CreateProcessW` recebe o executável explícito e uma command line mutável. O backend converte args e env de UTF-8 para UTF-16; os caminhos usam `filesystem::path` nativo. Os argumentos são serializados segundo a convenção do CRT Microsoft. Programas com parser próprio de command line e arquivos `.bat`/`.cmd` exigem tratamento do consumidor. A API não invoca shell automaticamente.

Fontes: [CreateProcessW](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-createprocessw), [parsing de argumentos do CRT](https://learn.microsoft.com/en-us/cpp/c-language/parsing-c-command-line-arguments?view=msvc-170).

Os handles herdáveis são listados em `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`, em vez de depender apenas da herança geral. Named pipes têm nomes aleatórios, instância única, rejeição de clientes remotos e ACL restrita ao SID efetivo. Essas escolhas seguem as características próprias da API Windows e permanecem encapsuladas no backend.

Fontes: [UpdateProcThreadAttribute](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute), [segurança de named pipes](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights).

## 5. Ambiente, cwd e busca do executável

O objeto `environment` controla herança e uma sequência de alterações. `nullopt` remove, `""` define valor vazio e alterações repetidas são aplicadas na ordem. O pai não recebe `setenv`, `putenv`, `SetEnvironmentVariable` nem `chdir`.

A biblioteca escolheu uma semântica própria explícita: a busca usa o PATH efetivo do filho. Isso evita depender de diferenças entre a busca nativa e o bloco de ambiente fornecido ao spawn. Caminhos relativos e entradas vazias de PATH usam o cwd efetivo. No Windows, chaves de ambiente são comparadas sem distinguir maiúsculas e minúsculas; no Linux, distinguem.

Copiar o ambiente não resolve mutações concorrentes que outra parte da aplicação faz no ambiente ou cwd globais. O consumidor precisa coordenar essas operações. Para execução determinística, forneça um caminho absoluto para o programa e o cwd desejado.

## 6. Integração com iostream

Os adaptadores implementam `streambuf`, permitindo `getline`, extração formatada, `read`, `write` e manipuladores. `underflow` preenche a área de leitura sem consumir o caractere retornado. `xsgetn` e `xsputn` têm caminhos para blocos grandes que evitam copiar pelo buffer intermediário quando ele está vazio.

Entrada usa 8 KiB mais uma posição de putback. A saída aceita buffer configurável; zero é o padrão para evitar bytes pendentes no destrutor. O uso de várias inserções pequenas deve escolher um buffer, como 8 KiB, e finalizar explicitamente. O benchmark mede exatamente esse custo.

Fontes: [streambuf.virt.get](https://eel.is/c++draft/streambuf.virt.get), [streambuf.virt.put](https://eel.is/c++draft/streambuf.virt.put).

O wrapper recebe o endpoint por movimento e mantém endereço estável. Isso evita que o código de captura e o buffer leiam o mesmo endpoint. Streams diferentes podem pertencer a threads diferentes; compartilhar um mesmo stream exige sincronização externa. `readsome()` não é um teste de prontidão do sistema operacional: aqui ele só observa os bytes já presentes no buffer.

Fontes: [iostreams.threadsafety](https://eel.is/c++draft/iostreams.threadsafety), [streambuf.pub.get](https://eel.is/c++draft/streambuf.pub.get).

Falhas nativas são guardadas em `last_error()` e viram estado de erro do stream, respeitando sua máscara de exceções. `finish()`/`close()` oferecem uma operação com `expected`: tentam transmitir o buffer e fecham mesmo se houver falha. Também propagam uma falha anterior ainda refletida em `stream.fail()`.

Os destruidores não fazem flush implícito potencialmente bloqueante. O próprio destrutor de `basic_ostream` não opera no `rdbuf`; esse contrato é implementado explicitamente pelo adaptador. No Windows, o flush do buffer C++ não chama `FlushFileBuffers`, pois essa função, aplicada à ponta servidor do pipe, pode esperar o cliente consumir os bytes.

Fontes: [ostream.cons](https://eel.is/c++draft/ostream.cons), [ostream.unformatted](https://eel.is/c++draft/ostream.unformatted), [FlushFileBuffers](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-flushfilebuffers).

## 7. Desempenho e memória

O caminho de callback sem captura mantém armazenamento independente da quantidade total de saída. Isso evita a string crescente de uma captura integral, mas não significa zero-copy: o kernel ainda transfere dados para o buffer do pai. O callback recebe uma visão emprestada e não exige uma nova string por bloco.

Os buffers de I/O do pai e os buffers do pipe no kernel são objetos diferentes. `io_options.buffer_size` controla a área usada pelas leituras/escritas do pump; não promete mudar a capacidade do pipe. O padrão de 64 KiB é um ponto inicial configurável. Ele não decorre de uma garantia sobre o tamanho de pipes do sistema operacional.

O limite de captura é por stream. Por padrão, atingir esse limite interrompe a retenção e continua a leitura, preservando o progresso do filho. Alternativamente, o consumidor pode selecionar término por overflow. Os contadores incluem bytes observados mesmo quando eles não foram retidos. A capacidade reservada por `std::string`, os buffers e o allocator continuam fazendo parte do RSS.

Redirecionar diretamente para arquivo evita passar o conteúdo pelo pump do pai. Usar callback é apropriado quando o consumidor precisa processar dados em tempo real. Capturar em string é conveniente para resultados pequenos. A escolha acompanha o destino dos dados, não apenas um número de benchmark.

Os resultados e limites da medição estão em a seção de validação incluída abaixo, `benchmark-linux.csv`, incluído no pacote e `iostream-benchmark.md`, incluído no pacote.

## 8. Ciclo de vida, timeout e falhas

`process` tem propriedade exclusiva do filho direto. Seu destrutor fecha os endpoints que ainda possui, solicita término forçado se necessário e recolhe o status. Esse último passo pode bloquear; uma função de limpeza do sistema não tem deadline de tempo real. O protótipo não possui reaper thread nem detach.

O timeout global começa em `communicate()`. Ele não limita o custo de abrir arquivos de redirecionamento, pesquisar caminhos ou criar o processo. Ao expirar, o resultado conserva os bytes observados e identifica o motivo. Callbacks que bloqueiam impedem o loop de observar o prazo até retornarem.

O prazo de drenagem após saída do filho é separado. Se um descendente continuar com uma ponta de escrita aberta, EOF pode não chegar. Após o limite configurado, a função fecha os endpoints restantes e sinaliza `output_incomplete`. Essa política evita espera indefinida, mas não encerra os descendentes.

O aplicativo também não pode recolher por fora um filho pertencente à biblioteca nem usar `SIGCHLD` com política incompatível com espera. Esses contratos precisam ficar explícitos quando houver integração com outros gerenciadores de processos.

## 9. Bibliotecas existentes como alternativa

Boost.Process v2 oferece processos integrados a executores Asio, inicializadores, pipes, ambiente e execução assíncrona com cancelamento. Para um projeto que já usa Asio e precisa administrar muitos subprocessos, reutilizar esse ecossistema evita manter boa parte do código nativo deste protótipo. A API atual foi estudada como referência; não foi usado código do Boost no pacote.

Fonte: [Boost.Process v2](https://www.boost.org/doc/libs/latest/libs/process/doc/html/index.html).

libuv oferece `uv_spawn`, configuração de args/env/cwd e stdio, ligado a seu event loop e callbacks. É outra opção para uma aplicação que já possui esse loop. Para uma biblioteca pequena, síncrona na borda e consumida por módulos C++, a dependência e o modelo de execução precisam ser uma escolha explícita.

Fonte: [libuv — process handle](https://docs.libuv.org/en/v1.x/process.html).

O protótipo nativo serve para medir se a ergonomia desejada e a independência de framework compensam o custo de manter backends e testes. A arquitetura não demonstra superioridade geral em relação a essas bibliotecas; não foi feito benchmark comparativo contra elas.

## 10. O que evoluir depois deste protótipo

1. Executar os testes no Windows real com MSVC e, se desejado, Clang-cl. Exercitar Unicode, env case-insensitive, fechamento de stdin com dados pendentes e cancelamento simultâneo à conclusão.
2. Definir gestão de árvore: process groups no Linux e Job Objects no Windows. O encerramento do filho direto já implementado não cobre compiladores ou servidores que geram descendentes.
3. Projetar um contexto compartilhado para muitos processos e eventual integração com Asio, corrotinas ou outro scheduler. O loop atual atende um processo por chamador.
4. Acrescentar uma fonte incremental de input quando dados não couberem numa string/span emprestada. Hoje é possível usar arquivo de stdin ou endpoints manuais.
5. Considerar conexão entre processos, adoção explícita de endpoints e políticas de saída graciosa somente com casos de uso concretos e regras de ownership definidas.
6. Fazer o gate de `import std` na matriz real de toolchains. Módulos de biblioteca padrão e BMIs dependem de compilador/configuração; não distribuir um BMI como arquivo universal.

Fonte para o último item: [CMake C++ modules](https://cmake.org/cmake/help/latest/manual/cmake-cxxmodules.7.html). Os `.cppm` próprios foram compilados no caminho padrão. O arquivo CMake permite a variante `import std` apenas quando a combinação instalada a anuncia.


---

# Validação e medições

Data: 13 de dezembro de 2026. Resultado do protótipo entregue, sem execução em Windows real.

## Matriz efetivamente verificada

| Verificação | Resultado | Alcance |
|---|---|---|
| Linux, módulos reais, Release | Passou | GCC 14.2, CMake 4.5.1, Ninja 1.13.2 |
| Integração de processos | 31 cenários passaram | Filhos reais, sem mocks |
| Casos nativos Linux | 5 cenários passaram | stdio fechado, CLOEXEC e SIGPIPE |
| Adaptador iostream | 8 cenários passaram | Buffering, bytes, EOF, erros, cancelamento e fechamento |
| Exemplos `capture` e `interactive` | Passaram | Execução de CMake e protocolo `lines` do fixture |
| ASan + UBSan | Os 44 cenários passaram | Unidades temporárias sem declarações de módulo; fixture compilado normalmente |
| LeakSanitizer | Não validado | Diagnóstico fatal de incompatibilidade com ptrace; desativado nessa rodada |
| Windows, compilação/link cruzados | Passaram | Clang 22.1.8 fornecido por Zig 0.17.1, alvo `x86_64-windows-gnu`, unidades temporárias sem declarações de módulo |
| Runtime Windows | Não executado | Handles, overlapped, races e EOF precisam de execução real |
| Módulos com MSVC / Clang-cl | Não executado | O build CMake está preparado; falta o gate nesses toolchains |
| `CXXPROC_IMPORT_STD=ON` | Não executado | O caminho validado usa headers no global module fragment |

O kernel usado foi Linux 6.18.64, x86-64, com glibc 2.41. Os testes de CTest concluíram em aproximadamente 0,79 s na execução registrada. O tempo não é um requisito de desempenho. O log dessa execução está em `test-log-linux.txt`.

## Cobertura de comportamento

Os testes incluem:

- stdin vazio fechado corretamente e transferência binária com todos os valores de byte, inclusive NUL.
- Escrita curta seguida de fechamento enquanto o filho adia a leitura.
- Filho que enche stdout e stderr antes de começar a ler stdin; o pai envia entrada maior que a capacidade dos pipes.
- Argumentos vazios, espaços, aspas, barras e metacaracteres preservados como argumentos.
- Código de saída diferente de zero, executável ausente e rejeição de NUL embutido.
- Ambiente substituído, variável removida, valor vazio, cwd independente e pesquisa no PATH do filho.
- Captura limitada que continua drenando, callback sem captura e término por overflow.
- Timeout de filho ocioso e de produtor continuamente ativo; cancelamento por stop token.
- stdin fechado pelo filho antes do envio completo, sem encerrar o pai por SIGPIPE.
- Arquivos de entrada/saída, append, merge de stderr, null e herança.
- Espera sem drenar, status em cache, operações manuais com timeout e escrita completa com deadline.
- Limpeza depois de exceção do callback, destruição e atribuição por movimento.
- Drenagem limitada quando um descendente retém pipe e ausência de crescimento na contagem de descritores em 25 execuções repetidas.
- stdio 0/1/2 do pai fechado, herança de stdio marcado CLOEXEC, sinal SIGPIPE previamente pendente e máscara/disposição preservadas.
- Formatação por stream, `peek`, `unget`, leituras grandes, protocolo com flush, EOF distinto de erro, pipe quebrado, escrita depois de close e propagação de erro por finish.

No Windows, também está preparado um teste para exit code 259, que não pode ser confundido com processo ativo. Ele foi compilado, mas não executado. Unicode e ambiente sem distinção de caixa continuam como gates adicionais de runtime Windows.

## Comandos do caminho modular

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4
ctest --test-dir build --output-on-failure
./build/cxxproc_capture cmake --version
./build/cxxproc_interactive ./build/cxxproc_test_child
```

Os builds padrão produziram um warning do GCC ao importar tipos da biblioteca padrão sobre atributos de `std::auto_ptr`. O protótipo não usa `auto_ptr`. Não foram adicionadas flags para esconder esse diagnóstico.

## Sanitizadores e a limitação do compilador

A tentativa de compilar os módulos com GCC 14.2 e `-fsanitize=address,undefined` terminou com erro interno em `cp/module.cc:9476`, durante a emissão da interface. Isso impediu validar diretamente essa combinação de módulos e instrumentação.

Para verificar o comportamento instrumentado, `tools/validation-amalgamation.cmake` gerou arquivos temporários com o mesmo código e sem as declarações `module`/`import`. Essa estratégia não valida a semântica de módulos. Ela permitiu executar a implementação, o adaptador e os testes sob ASan e UBSan; o build modular Release continuou sendo verificado separadamente.

```sh
cmake -DBACKEND=posix -DOUTPUT_DIR=build-validation \
  -P tools/validation-amalgamation.cmake

g++ -std=c++23 -O1 -g -fsanitize=address,undefined \
  -fno-omit-frame-pointer -pthread build-validation/process-tests.cpp \
  -o build-validation/process-tests
g++ -std=c++23 -O1 -g -fsanitize=address,undefined \
  -fno-omit-frame-pointer -pthread build-validation/iostream-tests.cpp \
  -o build-validation/iostream-tests
g++ -std=c++23 -O1 -g -fsanitize=address,undefined \
  -fno-omit-frame-pointer -pthread build-validation/posix-edge-tests.cpp \
  -o build-validation/posix-edge-tests

ASAN_OPTIONS=detect_leaks=0 ./build-validation/process-tests ./build/cxxproc_test_child
ASAN_OPTIONS=detect_leaks=0 ./build-validation/iostream-tests ./build/cxxproc_test_child
ASAN_OPTIONS=detect_leaks=0 ./build-validation/posix-edge-tests ./build/cxxproc_test_child
```

Não apareceram diagnósticos de acesso inválido ou comportamento indefinido nessa execução. Como o LeakSanitizer não pôde executar, isso não constitui uma análise de vazamentos de heap. A fixture não foi instrumentada nessa rodada; o alvo da verificação foi a biblioteca no processo pai.

## Compilação cruzada Windows

Também foram geradas unidades temporárias do backend Windows. Ambas as aplicações de teste compilaram e linkaram, incluindo as dependências nativas. O executável produzido foi identificado como PE32+ x86-64.

```sh
cmake -DBACKEND=windows -DOUTPUT_DIR=build-cross-final \
  -P tools/validation-amalgamation.cmake

zig c++ -target x86_64-windows-gnu -std=c++23 -O2 \
  -Wall -Wextra -Wpedantic build-cross-final/process-tests.cpp \
  -lbcrypt -ladvapi32 -o build-cross-final/process-tests.exe

zig c++ -target x86_64-windows-gnu -std=c++23 -O2 \
  -Wall -Wextra -Wpedantic build-cross-final/iostream-tests.cpp \
  -lbcrypt -ladvapi32 -o build-cross-final/iostream-tests.exe
```

No ambiente da pesquisa, o driver foi chamado como `python3 -m ziglang`; isso é apenas a forma de invocar o toolchain instalado, sem participação de Python na biblioteca, nos fixtures ou nos testes C++.

Essa verificação pegou uma ambiguidade entre conversões para `string_view` e `filesystem::path`, corrigida antes do pacote final. Não demonstra conformidade do build modular Windows nem comportamento do kernel em runtime.

## Benchmark de saída

Comando:

```sh
./build/cxxproc_bench ./build/cxxproc_test_child 16 9
```

Cada amostra transmite 16 MiB em stdout e 16 MiB em stderr, totalizando 32 MiB. O tempo inclui spawn, drenagem e espera. O modo de callback somente conta bytes; o modo de captura retém a saída. Cada caso tem nove medições, exceto o teste de spawn, que tem 45. O código verifica contadores e status em cada amostra. Valores completos, incluindo mínimo e p95, constam em `benchmark-linux.csv`.

| Caminho | Buffer do pai | Mediana | Vazão calculada |
|---|---:|---:|---:|
| Callback sem captura | 4 KiB | 33,684 ms | 950 MiB/s |
| Callback sem captura | 64 KiB | 15,548 ms | 2.058 MiB/s |
| Callback sem captura | 256 KiB | 14,162 ms | 2.260 MiB/s |
| Captura em strings | 4 KiB | 62,280 ms | 514 MiB/s |
| Captura em strings | 64 KiB | 29,536 ms | 1.083 MiB/s |
| Captura em strings | 256 KiB | 26,206 ms | 1.221 MiB/s |

Criar e esperar o fixture que retorna imediatamente, com três pipes configurados, teve mediana de 1,400 ms. Esse valor inclui o carregamento de um executável específico; não mede isoladamente o overhead da biblioteca.

O ambiente é compartilhado, sem afinidade de CPU nem controle de frequência. Houve caudas longas: o p95 de callback com 64 KiB foi 85,114 ms. Os benchmarks finais foram feitos sem outra compilação iniciada por esta tarefa, mas isso não isola a máquina de outras cargas. Os números orientam escolhas e não estabelecem um ranking universal de buffers ou backends.

## Benchmark de iostream

```sh
./build/cxxproc_iostream_bench ./build/cxxproc_test_child
```

Para 4.096 registros, totalizando 105.386 bytes:

| Caminho | Mediana |
|---|---:|
| `write_all` de texto já formatado | 1,581 ms |
| Vários `operator<<`, sem buffer | 20,460 ms |
| Vários `operator<<`, buffer de 8 KiB | 1,605 ms |

As duas versões com `operator<<` executam a mesma formatação dentro da região medida. O agrupamento das escritas reduziu a mediana por um fator de aproximadamente 12,7 nessa carga. A versão pré-formatada mede outra composição de trabalho: a preparação do texto fica fora do cronômetro.

As medições de blocos grandes variaram bastante. Elas não sustentam uma afirmação de que `iostream` seria intrinsecamente mais rápido que a API direta. Consulte `iostream-benchmark.csv` e `iostream-benchmark.md` para todos os intervalos e a metodologia.

## Próximos gates concretos

1. Build modular e execução desses mesmos testes em Windows real, com MSVC.
2. Stress de cancelamento overlapped e de preservação de bytes ao fechar a ponta de stdin no Windows.
3. Unicode em caminhos, argumentos e ambiente; chaves de env com diferença de caixa.
4. Matriz real do módulo `std` e da distribuição de fontes de módulos.
5. Se o consumidor precisar encerrar compiladores/servidores com descendentes: definir grupos/Job Objects antes de usar timeout como política de árvore.
