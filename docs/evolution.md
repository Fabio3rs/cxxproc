# Evolução do protótipo

## E0 — Referência inicial

Medição do commit `b637e61` em Linux, Release, Clang 23.1.2,
com `CXXPROC_IMPORT_STD=ON` e a interface local da libstdc++.
Os quatro alvos do CTest passaram em 0,76 s. Esta rodada mediu
somente Linux e reutilizou os benchmarks C++ existentes.

```sh
cmake -S . -B build-baseline -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=clang++ -DCXXPROC_IMPORT_STD=ON
cmake --build build-baseline -j4
ctest --test-dir build-baseline --output-on-failure
cd build-baseline
./cxxproc_bench ./cxxproc_test_child 16 9
./cxxproc_iostream_bench ./cxxproc_test_child
```

| Cenário | Amostras | Mediana (ms) | p95 (ms) |
|---|---:|---:|---:|
| Spawn, espera e três pipes | 45 | 1,018 | 1,166 |
| Callback, 32 MiB, buffer 4 KiB | 9 | 20,274 | 21,944 |
| Callback, 32 MiB, buffer 64 KiB | 9 | 10,799 | 12,481 |
| Callback, 32 MiB, buffer 256 KiB | 9 | 8,931 | 20,140 |
| Captura, 32 MiB, buffer 4 KiB | 9 | 45,221 | 49,348 |
| Captura, 32 MiB, buffer 64 KiB | 9 | 30,338 | 31,146 |
| Captura, 32 MiB, buffer 256 KiB | 9 | 30,102 | 32,107 |

No benchmark iostream, 16 MiB levaram 5,851 ms com escrita direta,
6,311 ms via stream sem buffer e 5,886 ms via stream com buffer de
8 KiB (medianas de cinco amostras). Para 105.386 bytes de registros,
as medianas foram 1,003 ms com dados pré-formatados, 51,126 ms
com inserções sem buffer e 1,455 ms com buffer de 8 KiB. Os tempos
incluem spawn e espera. O executável iostream não calcula p95/p99.

## Contratos a preservar

- O processo e cada endpoint têm um dono. Move assignment limpa
  o recurso antes possuído. O processo encerra e recolhe o filho
  direto na destruição e os endpoints transferidos sobrevivem com
  seus novos donos.
- Operações no mesmo objeto exigem exclusão externa, inclusive
  movimento e destruição. Endpoints distintos permitem servir
  canais em paralelo. O callback de captura roda no chamador e
  deve retornar sem reentrar no processo.
- `wait()` mantém stdin e os outputs como estão e preserva a posse
  do filho em timeout ou cancelamento. `communicate()` envia,
  fecha stdin, drena e recolhe, conserva a saída observada em
  timeout ou cancelamento e ignora canais transferidos. Um prazo
  separado limita a drenagem de pipes retidos por descendentes.
- Uma leitura com buffer não vazio retorna zero em EOF. Leituras
  e escritas podem progredir parcialmente. `write_all()` usa um
  prazo único e `write_some()` permite contabilizar o progresso.
  Saída inesperada do filho pode deixar dados disponíveis nos
  outputs e produzir erro de pipe fechado na escrita.
- Linux suprime o SIGPIPE da escrita sem mudar sua disposição
  global nem descartar um sinal já pendente. File actions limitam
  a herança de descritores. Windows usa uma lista de handles
  herdáveis e aguarda a conclusão da operação overlapped antes
  de liberar memória após cancelamento.
- Detalhes e evidência histórica em [research.md](research.md),
  [posix-notes.md](posix-notes.md), [windows-backend.md](windows-backend.md)
  e [iostream.md](iostream.md).

## Referências de API

- Boost.Process v2 integra I/O e espera a executores Asio. Esse
  modelo orienta o protótipo de integração com executores externos.
  [Boost.Process v2](https://www.boost.org/doc/libs/latest/libs/process/doc/html/index.html)
- Python oferece troca finita com `communicate()`. Em
  `Popen.communicate()`, o chamador é responsável por terminar
  o filho quando expira o prazo. Em cxxproc o pump controla essa
  etapa e retorna a saída parcial.
  [subprocess](https://docs.python.org/3/library/subprocess.html)
- Rust permite transferir a posse dos streams com `Option::take()`.
  A espera fecha stdin e o dono é responsável por recolher o filho.
  cxxproc já define espera sem fechar stdin e destruição com limpeza.
  [Rust Child](https://doc.rust-lang.org/std/process/struct.Child.html)
- QProcess conecta stdout ao stdin de outro processo e oferece
  integração com o event loop Qt. A conexão direta é a referência
  para a composição sem intermediação de bytes no pai.
  [QProcess](https://doc.qt.io/qt-6/qprocess.html)

## Plano incremental

1. E1. Expor descritor/handle emprestado e transferir endpoints com
   ownership explícito. Validar adoção de pipes, flags Linux e
   precondições overlapped Windows. Manter o recolhimento no processo.
2. E2. Implementar leitor opcional com buffer reutilizável, limite,
   sufixo preservado, delimitador incremental e prazo por operação.
   Medir antes de acrescentar um segundo escritor bufferizado.
3. E3. Reutilizar a drenagem existente para shutdown cooperativo.
   Verificar sinais Linux e limitações de grupos de console Windows.
4. E4. Integrar grupos ao spawn com `POSIX_SPAWN_SETPGROUP` e Job
   Objects. No Windows, associar o filho suspenso antes de retomá-lo.
   Testar limpeza de descendentes e explicitar a duração segura do
   identificador de grupo Linux.
   [posix_spawn](https://man7.org/linux/man-pages/man3/posix_spawn.3.html)
   [Job Objects](https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects)
5. E5. Compartilhar a resolução efetiva de executável com `which()`.
6. E6/E7. Conectar estágios por pipes nativos, bombear apenas canais
   observados pelo pai e limpar todo spawn parcial. Compartilhar o
   suporte de redirecionamento com mapeamentos explícitos e testar
   colisões e herança seletiva.
7. E8–E10. Comparar epoll/pidfd e IOCP em protótipos opcionais,
   pesquisar PTY/ConPTY e mensurar recursos nativos do filho e do
   grupo. Medir escalabilidade antes de estabilizar interfaces.
8. A cada etapa, ampliar os fixtures C++ e executar CTest. Usar
   Native Lab para sanitizers, sockets/loopback e MinGW com Wine.
   Validar integrações externas opcionais e ampliar os benchmarks
   com medidas de comunicação em regime permanente.

## E1 — Interoperabilidade nativa

`native_handle()` empresta o descritor Linux ou o `HANDLE` Win32
(representado por `void*` na interface). O empréstimo termina quando
o dono fecha, move, libera ou destrói o recurso. O descritor do
processo no Linux é um pidfd, quando disponível, e fecha ao recolher
o filho. No Windows o handle permanece disponível enquanto o objeto
possui o recurso, inclusive após a espera. O processo mantém a
responsabilidade de recolhimento durante toda sua vida.

`release()` de um endpoint transfere ao chamador a obrigação de
fechar o recurso. `adopt()` consome o recurso inclusive em caso de
erro. Use a ponta de leitura ou escrita correspondente, sem
operações pendentes e sem uso concorrente por outro dono. No Linux,
a adoção valida a direção de um pipe unidirecional e ativa
`FD_CLOEXEC` e `O_NONBLOCK`. A última flag também afeta descritores
duplicados que compartilham a mesma descrição de arquivo aberta.
No Windows, a adoção desabilita a herança. O chamador deve fornecer
um pipe em modo byte com `FILE_FLAG_OVERLAPPED` e a direção correta.
EOF observado e o evento interno do adaptador não são transferidos
junto com o handle.

A validação E1 no Native Lab passou com Clang e ASan/UBSan no
Linux (4 alvos CTest) e com Clang, MinGW-w64 e Wine (3 alvos).
O teste comum faz round-trip pelos endpoints liberados e adotados.
O teste Linux também usa `write(2)` no descritor emprestado,
verifica as flags e confirma fechamento após adoção rejeitada.
A execução em Windows nativo ainda não foi validada.

## E2 — Leitor bufferizado

Vincule `cxxproc::buffered` e use `import cxxproc.buffered;`.
`buffered_reader` recebe por movimento um `pipe_reader`. O tamanho
de cada leitura nativa é configurável e o armazenamento é reutilizado.
O módulo pode ser omitido com `CXXPROC_BUILD_BUFFERED=OFF`.

- `read_some(span)` copia para um buffer do chamador e retorna zero
  em EOF ou se o destino estiver vazio.
- `read_exactly(span)` retorna `true` após preencher o destino,
  ou `false` em EOF antecipado. Nesse caso o destino permanece
  intacto e `peek()` disponibiliza os bytes parciais.
- `read_until(delimiter, max_bytes)` consome o delimitador e retorna
  a carga anterior a ele. O limite inclui o delimitador, e uma
  sequência sem delimitador até o limite retorna `message_size`.
  Em EOF abaixo do limite, retorna a carga restante com
  `delimiter_found=false`. `read_line` usa LF e preserva CR.
- `read_all(max_bytes)` retorna a carga até EOF. Pode ler um byte
  além do limite para detectar excesso e preserva esse byte
  junto com o restante em caso de erro.
- `available()`, `peek()` e `consume()` operam sobre bytes em memória.
  `consume()` descarta até o tamanho disponível. Views retornadas
  valem até a próxima operação de leitura, movimento ou destruição.
  Delimitadores e destinos devem usar memória externa ao leitor.

Erros deixam os bytes já lidos disponíveis para inspeção, descarte
ou nova tentativa. A busca incremental usa uma tabela de prefixos
e atravessa fronteiras de leitura preservando bytes NUL. Cada
operação usa um prazo para todas as leituras e aceita stop token.
Comunicação em outros canais continua sob controle do consumidor.
A escrita continua disponível via `write_all()` e via iostream
quando há benefício em agregar pequenas inserções antes de flush.

A validação E2 passou em Linux Release com `import std` (5 alvos),
no fallback com headers (4 alvos), com ASan/UBSan no Native Lab
(5 alvos) e com MinGW-w64 e Wine no Native Lab (4 alvos).

## E3 — Encerramento cooperativo e forçado

`interrupt()`, `request_exit()` e `terminate()` enviam SIGINT,
SIGTERM e SIGKILL ao filho direto no Linux. O backend usa pidfd
quando disponível. [pidfd_send_signal(2)](https://man7.org/linux/man-pages/man2/pidfd_send_signal.2.html)

No Windows, `terminate()` usa `TerminateProcess`. Para um filho
ativo, as operações cooperativas retornam `operation_not_supported`.
CTRL+BREAK requer um grupo criado com `CREATE_NEW_PROCESS_GROUP`
que compartilhe o console do chamador e seu alcance inclui os
descendentes do grupo que compartilham esse console. O contrato
atual é dirigido ao filho e funciona também sem console.
[GenerateConsoleCtrlEvent](https://learn.microsoft.com/en-us/windows/console/generateconsolectrlevent)

`shutdown()` fecha stdin por padrão, espera `grace_period` e pede
a saída cooperativa se o filho ainda estiver ativo. Depois aguarda
mais `terminate_after`. A indisponibilidade da operação cooperativa
permite que a política prossiga para essa segunda espera.
Com `force=true`, o fim dessa espera solicita encerramento forçado
e recolhe o status. Com `force=false` (padrão), a expiração retorna
`timed_out` e mantém a posse do filho. A destruição posterior ainda
segue o contrato RAII do processo.

Durante as duas esperas, o pump drena stdout e stderr próprios,
contabiliza os bytes e os descarta. Após a saída do filho, o prazo
de drenagem já usado por `communicate()` limita a espera por EOF de
pipes retidos por descendentes. Endpoints transferidos continuam
sob responsabilidade do consumidor, que precisa fechar stdin ou
drenar os outputs que tomou para permitir uma saída espontânea.
EOF só é solicitado em stdin quando configurado e ainda em posse
do processo. O tempo de limpeza do sistema pode exceder os prazos
da política.

A validação E3 passou em Linux Release com `import std` (5 alvos),
com headers (4 alvos), com ASan/UBSan no Native Lab (5 alvos) e
com MinGW-w64 e Wine no Native Lab (4 alvos). O teste de drenagem
faz o filho escrever 1 MiB em cada saída antes de ler stdin.

## E4 — Grupos e descendentes

Configure `.process_group = cxxproc::group::new_group` em `command`
para criar um grupo privativo gerenciado pelo objeto `process`.
Por padrão, o objeto gerencia apenas o filho direto. Um grupo
é associado a um único spawn. A composição de vários filhos
independentes pode manter um dono para cada grupo, sem expor
um identificador de grupo que possa ser reutilizado pelo SO.

Em Linux, `POSIX_SPAWN_SETPGROUP` torna o filho líder antes do
exec. As operações de sinalização abrangem o grupo. Na coleta
do líder, `waitid(WNOWAIT)` observa a saída sem liberar seu PID.
A biblioteca envia SIGKILL aos membros restantes antes de
recolher o líder e nunca sinaliza o grupo atual do pai. A
aplicação deve manter a coleta exclusiva do filho e manter o
pai fora do grupo gerenciado. Processos que mudam de grupo ou
sessão podem escapar. [posix_spawn(3)](https://man7.org/linux/man-pages/man3/posix_spawn.3.html)
[waitid(2)](https://man7.org/linux/man-pages/man2/waitpid.2.html)

Em Windows, o backend cria um Job Object privativo com
`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` e associa o filho suspenso
antes de liberá-lo para execução. Se o job do pai impuser limites
incompatíveis com o aninhamento, a falha de associação impede
que o filho inicie. A biblioteca não solicita breakaway. A
cobertura depende de como os descendentes são criados e das
regras dos jobs ancestrais. Grupos de console são independentes
de Job Objects. [Job Objects](https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects)

A destruição e as ações forçadas de `communicate()` ou
`shutdown()` encerram o grupo opt-in. Esperar com sucesso
recolhe o líder e inicia a limpeza de membros remanescentes.
O status retornado é do líder. Ele pode indicar sucesso mesmo
quando o grupo ainda está terminando. A biblioteca não oferece
uma espera independente por todo o grupo nem recolhe netos em
Linux. Timeout ou cancelamento de `wait()` preserva a posse
enquanto o líder estiver ativo, assim como timeout de shutdown
sem autorização para forçar.

A validação E4 passou em Linux Release com `import std` (5 alvos),
com headers (4 alvos), com ASan/UBSan no Native Lab (5 alvos) e
com MinGW-w64 e Wine no Native Lab (4 alvos). Os testes observaram
EOF em um pipe herdado pelo descendente após saída espontânea do
líder, destruição e shutdown forçado. Windows nativo permanece
sem execução.

## E5 — Descoberta de executáveis

`cxxproc::which(program, options)` retorna o caminho localizado
usando o mesmo resolvedor de `spawn()`. `which_options` aceita
`cwd`, `env` e `search_path`. Entradas vazias de PATH usam o
cwd efetivo. Caminhos explícitos e `search_path=false` dispensam
a busca. Nesses casos `which()` ainda verifica o candidato,
enquanto `spawn()` delega a abertura ao sistema operacional.

Linux verifica arquivo regular e permissão de execução efetiva
com `faccessat`. Windows aplica o sufixo `.exe` quando necessário
e verifica o acesso de execução com `CreateFileW`, sem expandir
`PATHEXT`. A busca continua após um candidato inacessível e
distingue esse caso de ausência quando nenhum candidato é aceito.
O resultado é uma observação da busca. Trocas do arquivo,
mudanças no ambiente ou na política de execução e a validação
do formato pelo carregador podem alterar o resultado de um
`spawn()` posterior.
[faccessat(2)](https://man7.org/linux/man-pages/man2/access.2.html)
[CreateFileW](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew)

A validação E5 passou em Linux Release com `import std` (5 alvos),
com headers (4 alvos), com ASan/UBSan no Native Lab (5 alvos) e
com MinGW-w64 e Wine no Native Lab (4 alvos). Os testes cobrem
PATH vazio e removido, cwd, busca desabilitada, caminho explícito,
sufixo Windows e candidatos ausentes ou sem acesso.

## E6 — Pipelines

Vincule `cxxproc::pipeline` e importe `cxxproc.pipeline`.
A função `pipeline(span<pipeline_stage>, options)` executa a
sequência explícita de comandos. Cada conexão usa um pipe nativo
bloqueante, com stdout do produtor ligado diretamente ao stdin do
consumidor. O pai fecha sua cópia de cada ponta assim que pode.
A sequência explícita permite combinar comandos construídos em
tempo de execução, sem acrescentar um operador de composição.

A primeira entrada recebe `options.input`. O stdout final e o
stderr de cada estágio podem ser capturados, sujeitos ao limite
por stream. Para stderr, configure `capture_stderr=false` para
drenar e descartar, ou use o redirecionamento de `command` para
herdar, gravar em arquivo, mesclar ou descartar no sistema
operacional. Um stderr mesclado no stdout intermediário segue
pelo pipe até o próximo estágio. Redirecionamentos conflitantes
com as conexões intermediárias retornam erro.

A implementação reaproveita um pump de `communicate()` por
estágio, com a thread chamadora no último estágio e threads
temporárias nos anteriores. Bytes intermediários seguem apenas
pelo pipe. O prazo global começa antes do primeiro spawn e o
prazo restante é passado aos pumps. Timeout e stop interrompem
todos os estágios. Um spawn já em andamento pode terminar antes
de o cancelamento ser observado. Falhas no lançamento fecham os
pipes e recolhem processos já criados, retornando erro com o
índice do estágio quando o erro vem de `spawn()`.

O resultado mantém um `completion` por estágio. A política
normal usa o status do último, e `pipefail` seleciona o último
estágio com falha. Falhas de transporte e timeout afetam o
resultado global em ambas as políticas. Se um consumidor
encerrar cedo, o produtor observa o comportamento nativo de
pipe fechado (SIGPIPE/EPIPE no Linux ou falha de escrita no
Windows). O produtor pode tratar a falha conforme seu contrato.

O núcleo expõe `native_pipe::create()` e
`redirect::from_native(handle)` para a conexão direta. A
primeira API possui as duas pontas bloqueantes. A segunda
empresta uma ponta até o spawn retornar. O backend duplica o
recurso e posiciona apenas a cópia no canal do filho. O
chamador mantém seu handle e deve fornecer uma ponta adequada
à direção e ao modelo de I/O do programa filho. No Windows
o handle duplicado entra na lista seletiva de herança.

A suíte passou em Linux Release (6 alvos), Linux com headers
(5 alvos), Linux com ASan/UBSan (6 alvos) e com MinGW-w64 e Wine
(5 alvos). O teste reforçado também passou nas quatro
configurações, comparando todos os bytes após três estágios.

## E7 — Canais adicionais

No Linux, `command::extra_descriptors` contém pares
`{source, target}`, com destinos únicos a partir de 3. A
biblioteca duplica as fontes antes de aplicar qualquer troca,
portanto ciclos e múltiplos destinos para a mesma fonte são
válidos. As ações de spawn fecham os intervalos entre destinos
e aplicam `closefrom` após o último, sem depender de uma
fotografia da tabela de descritores do pai. Destinos baixos
evitam percorrer grandes intervalos de descritores. O sistema
precisa conseguir alocar descritores de preparação acima do
maior destino solicitado.

No Windows, `command::extra_handles` recebe itens
`{source, variable}`. A biblioteca duplica cada fonte e inclui
somente as cópias autorizadas na lista de herança. O filho
obtém o valor decimal do `HANDLE` pela variável indicada.
Os nomes em UTF-8 são tratados sem distinção de caixa.
`PATH` e colisões com nomes existentes ou com outras
entradas são rejeitados. Decodifique o valor como `uintptr_t`
antes de converter para `HANDLE`. O valor representa um recurso
Win32. Um consumidor que precise de um descritor CRT deve
criá-lo no próprio filho e observar a transferência de
propriedade da API CRT. A biblioteca conserva as flags das
fontes no pai.
[PROC_THREAD_ATTRIBUTE_HANDLE_LIST](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute)

Nos dois backends, mantenha as fontes vivas até `spawn()`
retornar e feche as pontas que só o filho usará depois da
criação. `communicate()` atende os streams padrão próprios.
O consumidor coordena o protocolo e as operações nos canais
extras. No Linux, um socket fornecido pelo consumidor pode
servir aos dois sentidos usando um único descritor, como nos
testes com `socketpair` e TCP loopback. Para semântica de pipe
nos dois sistemas, use duas instâncias de `native_pipe`, uma
por direção.
[socketpair(2)](https://man7.org/linux/man-pages/man2/socketpair.2.html)

No Native Lab passaram os sete alvos Linux com ASan/UBSan e
os seis com headers, incluindo loopback TCP. Passaram também
os cinco alvos MinGW-w64 e Wine. A execução Linux Release
no sandbox local passou em seis alvos e registrou o teste
de loopback como omitido por restrição de socket.

## E8 — Reactor Linux experimental

Vincule `cxxproc::async` e importe `cxxproc.async` no Linux.
O módulo é controlado por `CXXPROC_BUILD_ASYNC`. Um único
`async_loop` atende vários filhos e endpoints por epoll na
thread do chamador. `async_read_some`, `async_write_some` e
`async_wait` recebem callbacks de conclusão. `run_one()`
espera e despacha um callback. Um loop externo pode observar
o descritor epoll emprestado e agendar `next_deadline()`.
Em cada ativação, deve chamar `poll_one()` até retornar
`false`. [epoll(7)](https://man7.org/linux/man-pages/man7/epoll.7.html)

O reactor usa prazos absolutos de `steady_clock` e acorda por
eventfd quando um stop token é acionado em outra thread.
Cancelamento e prazo encerram a operação, deixando o processo
sob posse do consumidor. O consumidor mantém vivos buffers,
endpoints e processos enquanto emprestados, dirige o reactor
de uma thread por vez e evita mover ou fechar os objetos
durante a operação. Pode agendar novas operações em callbacks.
A destruição do loop desregistra operações pendentes e descarta
os callbacks. Cada escrita entrega o progresso obtido e cabe
ao consumidor reagendar o restante, o que mantém backpressure
sem fila interna de payloads.

A espera de processo usa pidfd e `try_wait()`. Quando o backend
não possui pidfd, inclusive após recolher o filho, o reactor
retorna `operation_not_supported` para essa espera. O núcleo
continua oferecendo seu fallback síncrono.
[pidfd_open(2)](https://man7.org/linux/man-pages/man2/pidfd_open.2.html)

### Alternativas avaliadas

- Um adaptador de corrotinas pode usar a conclusão para retomar
  um `coroutine_handle`. A API precisa definir a propriedade da
  frame, a remoção do registro se a corrotina for destruída e
  qual executor retoma a continuação. Os callbacks permitem
  experimentar scheduling externo sem comprometer esses contratos
  agora.
- Com Asio, um consumidor pode associar descritores POSIX
  duplicados ou transferidos em E1 a seu `io_context`.
  A aplicação deve manter uma única estratégia de leitura e
  o cxxproc continua responsável por recolher o filho.
  [Boost.Asio stream descriptors](https://www.boost.org/doc/libs/latest/doc/html/boost_asio/overview/posix/stream_descriptor.html)
- Windows já cria endpoints overlapped. IOCP é uma alternativa
  de escala para os pipes. Um protótipo Windows requer manter
  cada buffer e OVERLAPPED vivo até retirar sua conclusão da
  fila, inclusive após `CancelIoEx`. A notificação de saída do
  processo pode usar uma espera do thread pool que encaminha
  um pacote para a mesma fila. Associar handles do núcleo a
  outro dispatcher sem coordenar as conclusões misturaria
  domínios de execução. O módulo experimental atual só é
  construído no Linux.
  [Microsoft Learn sobre IOCP](https://learn.microsoft.com/en-us/windows/win32/fileio/i-o-completion-ports)

### Primeira comparação

```sh
cmake --build build --target cxxproc_async_bench cxxproc_test_child
./build/cxxproc_async_bench ./build/cxxproc_test_child 21
```

Linux Release com Clang 23.1.2 e `import std`. Cada filho
produz 64 KiB em cada saída. O tempo começa depois dos spawns
e inclui preparação, drenagem e coleta. A comparação usa um
reactor em uma thread ou um `communicate()` em uma thread por
filho, ambos com buffers de 16 KiB. Cada caso tem um aquecimento
e 21 amostras. Com essa quantidade, o p99 é a maior amostra.

| Método | Filhos | Mediana (ms) | p95 (ms) | p99 (ms) |
|---|---:|---:|---:|---:|
| epoll | 1 | 0,996 | 1,075 | 1,087 |
| threads | 1 | 1,008 | 1,108 | 1,142 |
| epoll | 8 | 0,988 | 1,109 | 1,183 |
| threads | 8 | 1,041 | 1,124 | 1,139 |
| epoll | 32 | 2,539 | 2,882 | 2,927 |
| threads | 32 | 1,105 | 1,262 | 1,283 |

A rodada de 32 filhos favoreceu a drenagem em paralelo nas
condições medidas. O reactor protótipo executa uma conclusão
por chamada e registra novamente o descritor para cada leitura.
O benchmark inclui esse custo, além de arbitragem do SO,
e ainda não mede o consumo de CPU e memória.

O CTest passou no Native Lab com ASan/UBSan (8 alvos)
e com headers (7). O Linux Release local passou nos sete
alvos executados e omitiu o teste TCP por restrição de socket.
O build MinGW-w64 e Wine executou os cinco alvos portáveis.

## E9 — Terminais interativos experimentais

Vincule `cxxproc::pty` e importe `cxxproc.pty`. Use
`spawn_pty(command, {.columns = 120, .rows = 40})` para
criar um `terminal` move-only. Ele oferece `read_some()`,
`write_all()`, `resize()`, `wait()` e `terminate()`.
Os três streams padrão pertencem ao terminal. O módulo usa
o mesmo spawn do núcleo para resolver o executável, preparar o
ambiente e aplicar regras de herança. Redirecionamentos
explícitos de stdio são rejeitados nessa modalidade.

No Linux, o filho começa em nova sessão. A abertura da ponta
escrava pelas file actions atribui o terminal de controle antes
do exec. A configuração padrão mantém a disciplina de linha
do terminal, inclusive eco e sinais como SIGINT produzido
pelo caractere de interrupção. Com `raw=true`, o host configura
o terminal inicialmente com `cfmakeraw`. O controle posterior
continua com o programa dentro do terminal. `resize()` aplica
`TIOCSWINSZ`, que permite ao kernel notificar o grupo de frente
com SIGWINCH. Após o fechamento da última ponta escrava,
`EIO` de leitura no mestre é traduzido para EOF.
[pty(7)](https://man7.org/linux/man-pages/man7/pty.7.html)

No Windows, o módulo carrega ConPTY quando o SO disponibiliza
a API. A criação liga dois pipes com pontas síncronas para o
ConPTY e pontas overlapped para o host. O filho é associado
pelo atributo de pseudoconsole em STARTUPINFOEX. O módulo usa
`ResizePseudoConsole` para redimensionar. A configuração
inicial `raw=true` retorna `operation_not_supported`; a
aplicação console configura seus próprios modos.
[Criação de uma sessão ConPTY](https://learn.microsoft.com/en-us/windows/console/creating-a-pseudoconsole-session)

O conteúdo do terminal pode incluir eco, conversão de fim de
linha, UTF-8 e sequências VT. O consumidor interpreta essas
sequências e precisa atender saída enquanto envia entrada
volumosa. `wait()` espera o filho sem drenar e, no Windows,
o objeto ConPTY fica aberto até a destruição do terminal.
Para consumo de saída no Windows, use prazos explícitos e
uma condição de término do próprio protocolo. Na destruição,
o host fecha suas pontas de I/O antes de fechar o ConPTY,
pois versões anteriores ao Windows 11 24H2 podem bloquear
se a saída ficar aberta sem drenagem.
[ClosePseudoConsole](https://learn.microsoft.com/en-us/windows/console/closepseudoconsole)

O teste Linux confirmou terminal de controle, dimensões iniciais
e após resize, SIGINT via Ctrl+C, modo raw e EOF após saída.
Passaram os nove alvos Linux com ASan/UBSan e os oito com
headers no Native Lab. No Linux Release local passaram os
oito alvos executados, com loopback omitido pelo sandbox.

O MinGW-w64 compilou o backend ConPTY e os cinco alvos sem
terminal passaram no Wine. O teste ConPTY iniciou o filho,
mas o Wine 9.0 deixou o stdio fora da pseudoconsole. A consulta
do fixture ao console falhou, inclusive com servidor X virtual.
O teste registra essa condição específica como omitida no Wine.
O comportamento de ConPTY em Windows nativo segue sem validação.
[Wine bug 58967](https://list.winehq.org/hyperkitty/list/wine-bugs%40list.winehq.org/thread/GZFPUCWW2VYIUH7BSBZT7BJ47H6RM7SW/)

## E10 — Recursos e observabilidade

Configure `command{.collect_usage = true}` para obter uma
amostra na coleta do filho. A mesma amostra fica disponível
em `process::usage()` e em `completion::usage`, inclusive em
`run()`, `communicate()` e `shutdown()`. Antes de observar
a saída, ou com a opção desativada, a amostra está ausente.
Cada métrica indisponível fica vazia. O tempo decorrido usa
`steady_clock` entre a chamada de criação do SO e a observação
da saída. Inclui o custo da criação e pode incluir tempo em
que o filho já terminou antes de o consumidor chamá-la.

No Linux, `wait4()` recolhe o filho e retorna CPU de usuário
e kernel, pico de RSS em KiB convertido para bytes e
operações de entrada e saída em bloco. O kernel pode agregar
contabilidade dos descendentes que o próprio filho recolheu.
Essa amostra não representa o total de um process group.
Os contadores em bloco não medem bytes nem todo I/O de pipe.
[wait4(2)](https://man7.org/linux/man-pages/man2/wait4.2.html)
[getrusage(2)](https://man7.org/linux/man-pages/man2/getrusage.2.html)

No Windows, as consultas ao handle do líder são
`GetProcessTimes`, `K32GetProcessMemoryInfo` e
`GetProcessIoCounters`. O pico é o working set retornado pelo
SO e pode ficar vazio após a saída. Para um Job Object, a
biblioteca tenta capturar CPU e I/O agregados imediatamente
antes de fechar o job e informa quantos membros estavam
ativos. Essa amostra inclui membros que já saíram e pode
ficar aquém dos totais produzidos durante a limpeza final.
Os campos de I/O do Windows e Linux têm fontes diferentes.
[GetProcessMemoryInfo](https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-getprocessmemoryinfo)
[Contabilidade de Job Objects](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_basic_and_io_accounting_information)

### Prioridade, afinidade e limites pesquisados

| Recurso | Linux | Windows |
|---|---|---|
| Prioridade | `setpriority`, com semântica de nice e permissões do SO | Classe de prioridade no spawn ou `SetPriorityClass` |
| Afinidade de CPU | `sched_setaffinity` opera por thread, com restrições de cpuset | `SetProcessAffinityMask` ou APIs de grupos de processadores |
| Memória | `RLIMIT_AS` limita espaço de endereçamento; `memory.max` atende cgroups delegados | Limites de memória por processo ou job controlam memória comprometida |
| Tempo de CPU | `RLIMIT_CPU` impõe um orçamento por processo; `cpu.max` limita taxa de CPU de um cgroup | Limites de tempo de usuário por processo ou job e controle separado de taxa |
| Quantidade de processos | `RLIMIT_NPROC` conta tarefas pelo UID real; `pids.max` limita tarefas no cgroup | `ActiveProcessLimit` no job restringe processos ativos |

As opções de prioridade e afinidade afetam políticas distintas
por plataforma. Alterações depois do spawn Linux permitem uma
janela em que o filho já executa. Para aplicar limites antes do
trabalho do filho, seria necessário definir um mecanismo de
lançamento com configuração anterior ao exec ou integração
com um cgroup delegado. O backend Linux atual usa
`posix_spawn`. No Windows, a criação suspensa e a associação
ao job já permitem uma configuração anterior a `ResumeThread`,
sujeita a direitos e limites herdados. Esses controles
permanecem pesquisa de API. A implementação de métricas não
muda a política de recursos nem cria threads de amostragem.
[setpriority(2)](https://man7.org/linux/man-pages/man2/setpriority.2.html)
[sched_setaffinity(2)](https://man7.org/linux/man-pages/man2/sched_setaffinity.2.html)
[getrlimit(2)](https://man7.org/linux/man-pages/man2/getrlimit.2.html)
[cgroup v2](https://docs.kernel.org/admin-guide/cgroup-v2.html)
[SetPriorityClass](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-setpriorityclass)
[SetProcessAffinityMask](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-setprocessaffinitymask)
[Limites básicos do job](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_basic_limit_information)
[Limites estendidos do job](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_extended_limit_information)

Os testes E10 confirmaram opt-in, CPU e RSS no Linux,
preservação da amostra após esperas repetidas e separação de
líder e Job Object. A consulta combinada do job não produziu
a amostra no Wine 9.0. O fallback de contabilidade básica
permitiu observar o descendente ainda ativo e mantém os campos
de I/O do grupo vazios. Passaram nove alvos no Native Lab com
ASan/UBSan, oito com headers e cinco com MinGW-w64 e Wine.
O ConPTY permaneceu omitido no Wine pelo motivo de E9.

## Integrações externas opcionais

Em um build Linux nativo, ative `CXXPROC_BUILD_EXTERNAL_TESTS`.
O CMake detecta as ferramentas instaladas, registra apenas os
casos disponíveis e usa o rótulo CTest `external`. A suíte pode
ser configurada com `CXXPROC_BUILD_TESTS=OFF` e exige o módulo
bufferizado. Os casos de pipeline e terminal também exigem seus
respectivos módulos.

```sh
cmake -S . -B build -DCXXPROC_BUILD_EXTERNAL_TESTS=ON
cmake --build build --target cxxproc_external_tools
ctest --test-dir build -L external --output-on-failure
```

| Ferramenta | Verificação |
|---|---|
| Git | `cat-file --batch-command` responde a `info` e `contents` na mesma sessão. O blob temporário contém NUL. |
| Neovim | `--embed --headless` responde a duas consultas `nvim_eval` sem plugins, usando quadros MessagePack fixos do teste. |
| LLVM | O teste consulta o endereço de uma função com `nm` e valida duas respostas do mesmo `llvm-symbolizer`. |
| `cat` e `cmp` | Um pipeline nativo compara todos os bytes de um arquivo que contém os 256 valores possíveis. |
| Shell interativo | `sh -i` recebe uma linha de comando pelo PTY, emite uma resposta distinta do eco e encerra após `exit`. |

Os testes executam as ferramentas diretamente. O shell aparece
somente como programa explícito do teste de terminal. Nenhuma
implementação dos protocolos externos faz parte da biblioteca.
[Git cat-file](https://git-scm.com/docs/git-cat-file)
[API do Neovim](https://neovim.io/doc/user/api.html)
[llvm-symbolizer](https://llvm.org/docs/CommandGuide/llvm-symbolizer.html)

Os cinco casos externos passaram no Linux Release, com
ASan/UBSan e com headers no Native Lab. A matriz do Native Lab
somou 14 alvos com sanitizers e 13 com headers, incluindo os
testes fundamentais. O build Linux independente também executou
os cinco casos com `CXXPROC_BUILD_TESTS=OFF`.

## Benchmarks de transporte completos

```sh
cmake --build build --target cxxproc_transport_bench cxxproc_test_child
./build/cxxproc_transport_bench ./build/cxxproc_test_child 21
```

O executável C++ mede 16 B, 64 B, 256 B, 1 KiB, 4 KiB, 64 KiB,
1 MiB e 16 MiB. A rodada observada em Linux Release usou Clang
23.1.2, `import std`, um aquecimento por cenário e 21 amostras
por série. Os [dados CSV](benchmark-transport-linux.csv) contêm
92 séries. Os percentis usam o método de posto mais próximo
(`ceil(n * p)`). Com 21 amostras, o p99 é o máximo observado.

- Spawn mede a chamada de criação separadamente de EOF e coleta.
  O encerramento forçado começa após o filho sinalizar prontidão.
  Cancelamento mede o intervalo de `request_stop()` até o join
  da thread que chama `wait()`, e pode incluir escalonamento
  antes da entrada no wait.
- Round-trip bruto, leitura de tamanho conhecido e leitura
  delimitada usam um único filho persistente por cenário.
  Os buffers avaliados no leitor são 4, 64 e 256 KiB. Cada
  round-trip valida os bytes recebidos e exclui spawn, aquecimento
  e encerramento. Para o caso delimitado, o throughput inclui
  os dois bytes do delimitador em cada direção.
- A transferência unidirecional conta os bytes no filho. A
  transferência bidirecional envia e drena simultaneamente,
  verificando todos os bytes de volta. Ambas começam após o spawn
  e terminam na resposta final do filho. Para mensagens pequenas,
  a amostra agrega mensagens até atingir pelo menos 256 KiB de
  entrada. A variante bidirecional inclui a criação e o join da
  thread escritora e o custo da verificação dos bytes.
- Pipelines nativos medem dois ou quatro estágios com spawn,
  transferência, captura e coleta. A taxa usa a carga útil
  entregue, sem multiplicá-la pelo número de estágios.
  Para escalabilidade de atendimento de vários filhos após
  spawn, veja a comparação E8 de 1, 8 e 32 processos.
- CPU do pai é o delta durante a região cronometrada. CPU do
  filho e pico de RSS, quando presentes, cobrem sua vida inteira.
  O RSS do pai é o pico acumulado até o fim da série. Em Linux,
  a contabilidade do filho pode refletir páginas residentes
  herdadas antes de exec. Os picos servem como observações do
  processo, sem isolar o custo de memória de cada operação.

| Cenário | Mediana | p95 | p99 |
|---|---:|---:|---:|
| Spawn | 203,080 µs | 236,401 µs | 277,821 µs |
| Fechar stdin e recolher | 945,152 µs | 1.095,923 µs | 1.172,362 µs |
| Forçar encerramento e recolher | 134,670 µs | 179,491 µs | 209,241 µs |
| Cancelar espera e fazer join | 23,600 µs | 36,290 µs | 53,190 µs |
| Round-trip de 16 B | 12,560 µs | 13,360 µs | 17,460 µs |
| Unidirecional de 16 MiB | 5,423 ms | 5,879 ms | 6,511 ms |
| Bidirecional de 16 MiB | 25,340 ms | 25,939 ms | 27,113 ms |
| Pipeline de quatro estágios e 16 MiB | 20,825 ms | 22,619 ms | 23,200 ms |

São tempos e contadores observados no ambiente de teste,
sem metas de regressão predefinidas. As medições de baseline
de E0, de iostream e de escalabilidade de E8 continuam
reproduzíveis com seus executáveis originais.

No Native Lab, uma amostra por série percorreu os 92 cenários
com headers, ASan/UBSan e MinGW-w64 com Wine. A suíte da mesma
árvore passou com 13 alvos no fallback Linux, 14 com
sanitizers e cinco no Wine, com ConPTY omitido conforme E9.

## Auditoria de entrega

| Requisito | Evidência na árvore final |
|---|---|
| Investigação, plano e E0 | Contratos e matriz inicial no início deste documento. A rodada de referência executou a suíte antes de alterar a API e preservou os CSV históricos. |
| E1, ownership e interoperabilidade | `process_integration` transfere e readota endpoints. `posix_edge_cases` usa `write(2)` em um descritor emprestado e verifica flags e fechamento após falha. A integração de handles Windows usa a API Win32. |
| E2, enquadramento e sessões persistentes | `buffered_integration` cruza fronteiras internas com delimitadores multibyte, verifica limites, EOF incompleto, NUL e recuperação de prefixo após timeout. O filho processa 4.096 requisições de tamanho variável, escreve duas respostas juntas por requisição e termina com status 41 após uma resposta parcial. |
| E3 e E4, ciclo de vida | `process_integration` verifica SIGINT/SIGTERM/SIGKILL no Linux, EOF voluntário, dois pipes saturados, filho que ignora SIGTERM, timeout sem perda de posse e encerramento do grupo opt-in. Descendentes que seguram pipes cobrem saída do líder, destruição, shutdown e drenagem limitada. |
| E5, resolução | Os casos de `which` cobrem PATH substituído, vazio e removido, cwd, busca desabilitada, candidato inacessível, caminho ausente e sufixo Windows. |
| E6, composição | `pipeline_integration` verifica bytes após três estágios, consumidor lento, stderr por estágio, interrupção de escrita quando o consumidor sai, pipefail, stop e prazo global. Repete 24 falhas de spawn depois do primeiro estágio e verifica descritores/handles. Linux também confirma que não há filho a recolher. |
| E7, canais adicionais | `posix_edge_cases` valida fontes e destinos cíclicos com socketpair. `posix_loopback_channel` usa TCP real no Native Lab. `process_integration` verifica passagem seletiva e colisão de nomes de handles no Windows. |
| E8, reactor experimental | `async_integration` verifica operações em pipes, saída do filho via pidfd, cancelamento, prazo absoluto, descarte de operação pendente ao destruir o loop e consumo de CPU durante espera ociosa. O benchmark compara epoll com pumps separados para 1, 8 e 32 filhos. |
| E9, terminal experimental | `pty_integration` verifica controle de sessão, redimensionamento, raw, SIGINT produzido pelo terminal e EOF em Linux. A compilação MinGW-w64 foi verificada. A sessão ConPTY nativa segue sem validação. |
| E10, observabilidade | `process_integration` verifica coleta opt-in, armazenamento da amostra, métricas do líder e contabilidade separada no Job Object. As opções de controle pesquisadas e suas diferenças estão em E10. |
| Integrações, benchmarks e exemplos | Os cinco testes `external` também funcionam sem a suíte fundamental. Os CSV registram amostras medidas e os comandos de reprodução. Os exemplos `capture` e `interactive` compilaram e executaram em Linux. |

A auditoria apertou o prazo do leitor bufferizado para incluir
preparação e busca de delimitador, preservando os bytes obtidos
se o prazo expirar após uma leitura. Timeout zero permite usar
dados em memória e tentar uma leitura nativa imediata. O
pipeline prioriza timeout e falhas de I/O sobre drenagem
incompleta ou cancelamento induzido. No Windows, a limpeza
de emergência do pump deixa de esperar indefinidamente quando
o encerramento forçado retorna erro.

### Matriz final

| Configuração | CTest |
|---|---|
| Linux Release com módulos e `import std` | 13 passaram. Loopback TCP omitido pela restrição do sandbox local. |
| Native Lab Linux com `import std`, ASan e UBSan | 14 passaram, incluindo TCP loopback e as cinco integrações externas. |
| Native Lab Linux com fallback de headers | 13 passaram, incluindo TCP loopback e as cinco integrações externas. |
| Linux com núcleo e headers, todos os adaptadores opcionais desligados | 2 passaram. TCP loopback omitido pelo sandbox local. |
| Native Lab Clang e MinGW-w64 com Wine | 5 passaram. ConPTY omitido após confirmar o defeito de anexação do Wine descrito em E9. |

O README caracteriza a entrega como protótipo. Os módulos
opcionais são independentes do núcleo. A configuração de build
e os alvos novos são C++23, sem dependência de runtime Python.
Os quadros de teste de protocolos permanecem em
`tests/external_tools.cpp`. O alvo interativo invoca um shell
somente quando o teste o escolhe como executável.

A autorização de shutdown forçado, o gerenciamento opt-in de
descendentes e a diferença entre criação e comunicação em
regime permanente são explícitos. O backend assíncrono medido
usa Linux. A integração com executores, corrotinas, Asio e IOCP
permanece experimental ou pesquisada conforme E8. Windows
nativo e MSVC não foram executados, portanto a compilação e os
resultados de runtime Windows registrados se limitam a MinGW-w64
e Wine. Os avisos de RTTI do GNU ld na configuração MinGW são
os mesmos registrados na validação histórica.
