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
| `CXXPROC_IMPORT_STD=ON` | Passou em 16/12/2026 | Clang 23.1.2 com libstdc++ 14 em Linux e libstdc++ 13 no MinGW-w64 |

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

## MinGW e Wine

Em 16/12/2026, no NativeLab, os três testes passaram com Clang 23.1.2, MinGW-w64 x86-64, GNU ld, CMake 4.5.1 e Wine 9.0. O teste de importação usa `std` e `cxxproc` na mesma unidade. Os outros dois cobrem 28 cenários de processos e 8 de streams. A execução no Windows nativo continua pendente.

```sh
cmake -S . -B build-mingw -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCXXPROC_IMPORT_STD=ON -DCMAKE_SYSTEM_NAME=Windows \
    -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_CXX_COMPILER_TARGET=x86_64-w64-windows-gnu \
    -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres \
    -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=$(command -v x86_64-w64-mingw32-ld) -static" \
    -DCMAKE_CROSSCOMPILING_EMULATOR="$(command -v wine)"
cmake --build build-mingw -j4
ctest --test-dir build-mingw --output-on-failure
```

Com LLD e link estático, `iostream_integration` falhou ao escrever em um pipe fechado, inclusive com `CXXPROC_IMPORT_STD=OFF`. O GNU ld emitiu avisos de seções duplicadas de RTTI de tamanhos diferentes, mas os testes passaram.
