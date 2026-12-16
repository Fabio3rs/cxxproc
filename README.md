# cxxproc — protótipo de subprocessos em C++23

Biblioteca independente com módulos C++ e dois backends nativos. O núcleo oferece execução, ambiente, redirecionamentos, pipes, cancelamento e captura. O módulo opcional `cxxproc.iostream` acrescenta `std::istream`/`std::ostream`.

O projeto foi criado como protótipo para avaliar arquitetura, ergonomia e comportamento. O Linux foi executado e medido. O backend Windows passou nos testes com Clang, MinGW-w64 e Wine. A execução no Windows nativo e o build com MSVC ainda precisam ser validados. Consulte [a pesquisa e o contrato](docs/research.md) e [a validação](docs/validation.md).

## Executar e capturar

```cpp
#include <chrono>
#include <iostream>
import cxxproc;

using namespace std::chrono_literals;

int main() {
    auto result = cxxproc::run({
        .program = "cmake",
        .args = {"--version"},
        .env = {.changes = {{"LC_ALL", "C"}}}
    }, {
        .timeout = 5s,
        .max_capture_bytes = 1024 * 1024
    });

    if (!result) {
        std::cerr << result.error().message() << '\n';
        return 1;
    }
    std::cout << result->out;
    std::cerr << result->err;
    return result->success() ? 0 : 1;
}
```

Os argumentos excluem `argv[0]`. Não há shell implícito. O ambiente e o cwd do pai permanecem intactos. Por padrão, os três streams são pipes; `run()`/`communicate()` fecham stdin após enviar `input`, inclusive quando ele está vazio.

`result->success()` verifica o motivo do término e o status do processo. Verifique também `stdout_truncated`, `stderr_truncated` e `output_incomplete` quando a integridade da saída capturada for necessária.

## Compilar

Para usar `import std` no Linux, o caminho validado usa glibc ≥ 2.34, Clang 23.1.2 com `clang-scan-deps`, CMake 4.5.1 e Ninja. O GCC 14.2 foi testado em Release com headers. O CMake do projeto declara mínimo 3.28; essa versão mínima não foi testada. Nenhuma biblioteca de runtime externa é necessária além das bibliotecas do sistema e da biblioteca padrão C++.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++
cmake --build build -j
ctest --test-dir build --output-on-failure

./build/cxxproc_capture cmake --version
./build/cxxproc_interactive ./build/cxxproc_test_child
```

No Windows, use um terminal de desenvolvimento MSVC com CMake e Ninja disponíveis:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=cl
cmake --build build
ctest --test-dir build --output-on-failure
```

Esse comando Windows é o gate a executar, não um resultado já confirmado. O alvo usa as bibliotecas nativas `bcrypt` e `advapi32`.

Para consumir pelo CMake:

```cmake
add_subdirectory(path/to/cxxproc-prototype)
target_link_libraries(my_app PRIVATE cxxproc::cxxproc)
# Acrescentar somente se houver import cxxproc.iostream:
target_link_libraries(my_app PRIVATE cxxproc::iostream)
```

Opções CMake:

| Opção | Padrão | Efeito |
|---|---|---|
| `CXXPROC_BUILD_IOSTREAM` | `ON` | Constrói o adaptador separado |
| `CXXPROC_BUILD_BUFFERED` | `ON` | Constrói o leitor bufferizado opcional |
| `CXXPROC_BUILD_PIPELINE` | `ON` | Constrói o módulo opcional de pipelines |
| `CXXPROC_BUILD_ASYNC` | `ON` | Constrói o reactor experimental no Linux |
| `CXXPROC_BUILD_PTY` | `ON` | Constrói o módulo experimental PTY/ConPTY |
| `CXXPROC_BUILD_TESTS` | `ON` | Constrói testes C++ de integração |
| `CXXPROC_BUILD_EXTERNAL_TESTS` | `OFF` | Registra testes de integração com ferramentas instaladas em Linux nativo |
| `CXXPROC_BUILD_BENCHMARKS` | `ON` | Constrói benchmarks reproduzíveis |
| `CXXPROC_BUILD_EXAMPLES` | `ON` | Constrói exemplos completos |
| `CXXPROC_IMPORT_STD` | `AUTO` | Prefere o módulo nativo, compila a interface local com Clang e libstdc++ se faltar o manifesto ou usa headers nas demais configurações sem suporte |

### Usar `import std`

Com CMake ≥ 4.5, o projeto usa o manifesto da biblioteca padrão quando disponível. Se o Clang não encontrar `libstdc++.modules.json`, o CMake compila [a interface local](cmake/std.cppm) com os headers instalados e inclui o inicializador em `cxxproc`. A interface veio do `webcalendar` e deriva da libstdc++ 15.2. As [licenças](cmake/licenses/) acompanham o código. As APIs disponíveis dependem dos headers. No MinGW, alguns wrappers C de formatação e tempo têm ligação interna e ficam fora das exportações.

Use `-DCXXPROC_IMPORT_STD=ON` para exigir o módulo ou `OFF` para usar headers nos fragmentos globais. Se um build anterior salvou `OFF`, reconfigure com `-DCXXPROC_IMPORT_STD:STRING=AUTO`. A seleção automática verifica o manifesto durante a configuração. Se a interface for incompatível com os headers instalados, a compilação reportará o erro.

O [teste de importação](tests/import_std.cpp) mostra como usar `import std;` junto com `import cxxproc;`. Para reproduzir o teste cruzado com MinGW e Wine, consulte [a validação](docs/validation.md#mingw-e-wine).

## Opções de execução

```cpp
cxxproc::command cmd{
    .program = "compiler",
    .args = {"source.cpp", "-o", "program"},
    .cwd = "work",
    .env = {
        .inherit = true,
        .changes = {
            {"MODE", "release"},
            {"EMPTY_VALUE", ""},
            {"REMOVE_THIS", std::nullopt}
        }
    },
    .in = cxxproc::redirect::null(),
    .out = cxxproc::redirect::file("stdout.log"),
    .err = cxxproc::redirect::file("stderr.log", true)
};
```

O exemplo acima é um trecho ilustrativo. Os arquivos relativos de redirecionamento usam o cwd do filho. `inherit()`, `pipe()`, `null()` e `file(path, append)` estão disponíveis para os três streams; `to_stdout()` é exclusivo de stderr.

`search_path=true` pesquisa no `PATH` efetivo do filho, depois dos overrides de ambiente. Sem `PATH`, uma pesquisa de nome simples falha. Entradas vazias de `PATH` representam o cwd do filho. Um caminho com diretório, ou `search_path=false`, permite execução sem pesquisa. No Windows, nomes sem extensão recebem `.exe`; não se usa `PATHEXT` nem um interpretador de comandos.

Use `cxxproc::which(program, options)` para consultar o [mesmo resolvedor de executáveis](docs/evolution.md#e5--descoberta-de-executáveis) antes de criar um processo.

## Entrada e saída em fluxo

```cpp
std::uint64_t received = 0;
auto result = cxxproc::run(cmd, {
    .input = binary_or_text_input,
    .timeout = 30s,
    .buffer_size = 64 * 1024,
    .capture_stdout = false,
    .capture_stderr = false,
    .on_output = [&](cxxproc::channel stream, std::span<const std::byte> bytes) {
        received += bytes.size();
        consume_chunk(stream, bytes);
    }
});
```

`cmd`, `binary_or_text_input` e `consume_chunk` pertencem ao consumidor nesse trecho. Para observar dados via callback, configure os streams desejados como `pipe()`. A visão dos bytes vale apenas durante a chamada. Um bloco pode terminar no meio de uma linha, de uma mensagem ou de uma sequência UTF-8. O callback executa no thread chamador e deve retornar para o pump continuar.

A entrada é emprestada até a função retornar. `std::string_view` preserva NUL quando construído com tamanho explícito. A saída capturada também preserva bytes; não há transcodificação ou normalização de fim de linha.

## Uso interativo com iostream

```cpp
auto child = cxxproc::spawn({
    .program = server_path,
    .args = {"lines"},
    .err = cxxproc::redirect::inherit()
});
if (!child) throw std::runtime_error(child.error().message());

cxxproc::pipe_ostream input{
    child->take_stdin(), {.buffer_size = 8192, .io_timeout = 2s}
};
cxxproc::pipe_istream output{
    child->take_stdout(), {.io_timeout = 2s}
};

input << "hello\n" << std::flush;
std::string reply;
std::getline(output, reply);
auto closed = input.finish();
auto status = child->wait(2s);
```

O exemplo completo com tratamento de erros está em `examples/interactive.cpp`. Ele usa um protocolo curto de pedido/resposta do fixture. Transmissões volumosas simultâneas exigem `communicate()` ou um consumidor que atenda todos os canais; a presença de streams não cria esse agendamento.

Entrada tem buffer de 8 KiB por padrão. Saída não adiciona buffer por padrão; `buffer_size=8192` agrupa inserções pequenas. `flush()` envia os bytes pendentes sem fechar stdin. `finish()`/`close()` enviam, fecham e retornam erros; o destrutor apenas fecha, sem escrita potencialmente bloqueante. Com buffer opcional, chame `finish()` explicitamente.

Os adaptadores recebem propriedade exclusiva dos endpoints e não são movíveis. Um endpoint transferido por `take_*()` deixa de ser atendido por `communicate()`.

Para enquadrar dados binários ou linhas com um prazo por operação, use o [leitor bufferizado](docs/evolution.md#e2--leitor-bufferizado).

O módulo [`cxxproc.pipeline`](docs/evolution.md#e6--pipelines) conecta subprocessos por pipes nativos e conserva o status individual de cada estágio.

Para canais além dos streams padrão, consulte [o mapeamento de descritores Linux e handles Windows](docs/evolution.md#e7--canais-adicionais).

## Ciclo de vida e limites

O objeto `process` possui o filho direto. `wait()` somente espera; `communicate()` atende os pipes e espera. Destruir um processo ainda ativo o encerra e recolhe seu status. O gerenciamento de descendentes é opt-in com `.process_group = cxxproc::group::new_group`. Consulte [os contratos de grupos](docs/evolution.md#e4--grupos-e-descendentes).

`shutdown()` drena os pipes próprios enquanto aguarda a saída do filho e permite autorizar encerramento forçado após os prazos configurados. Consulte o [contrato de encerramento](docs/evolution.md#e3--encerramento-cooperativo-e-forçado).

O timeout de `communicate()` começa após o spawn e inclui a troca de dados. Cancelamento e timeout encerram o filho direto ou o grupo opt-in e retornam a saída parcial. Limpeza pelo sistema operacional e callbacks não têm garantia de tempo real. Um prazo separado de drenagem após a saída do filho evita espera indefinida quando um descendente retém um pipe.

O limite padrão de captura é 8 MiB por stream. O comportamento padrão trunca a retenção e continua drenando; `overflow_policy::terminate` encerra o filho ao exceder o limite. O limite controla bytes retidos, não o RSS exato.

Use `collect_usage=true` em `command` para consultar [métricas de encerramento](docs/evolution.md#e10--recursos-e-observabilidade).

Veja também os [testes externos opcionais](docs/evolution.md#integrações-externas-opcionais) com Git, Neovim, LLVM e ferramentas de terminal.

O [benchmark de transporte](docs/evolution.md#benchmarks-de-transporte-completos) mede criação, encerramento, leitura e pipelines em tamanhos de 16 B a 16 MiB.

## Organização

| Arquivo | Responsabilidade |
|---|---|
| `src/cxxproc.cppm` | API pública e contratos |
| `src/cxxproc_common.cpp` | `run()` e escrita completa com deadline |
| `src/cxxproc_posix.cpp` | Backend Linux |
| `src/cxxproc_windows.cpp` | Backend Windows |
| `src/cxxproc.iostream.cppm` | Adaptadores de streams |
| `tests/*.cpp` | Fixtures e testes reais de subprocessos |
| `bench/*.cpp` | Benchmarks de transporte e streams |
| `docs/research.md` | Decisões, referências, alternativas e evolução |
| `docs/validation.md` | Evidência e limites da validação |

Os backends são implementation units do módulo `cxxproc`; não existem headers públicos correspondentes nem arquivos `.inc`. O adaptador contém suas definições no próprio `.cppm`.
