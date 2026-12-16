# Adaptador opcional de iostream

O módulo `cxxproc.iostream` adapta os endpoints de bytes do módulo `cxxproc`. Ele permite usar `std::getline`, `operator>>`, `operator<<`, `read` e `write`, sem introduzir formatação ou buffering no transporte utilizado por `communicate()`.

## Uso

```cpp
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
import cxxproc.iostream;

using namespace std::chrono_literals;

auto child = cxxproc::spawn({
    .program = "/absolute/path/to/line_server",
    .err = cxxproc::redirect::inherit()
});
if (!child) throw std::runtime_error(child.error().message());

cxxproc::pipe_ostream input{
    child->take_stdin(), {.buffer_size = 8192, .io_timeout = 2s}
};
cxxproc::pipe_istream output{
    child->take_stdout(), {.buffer_size = 8192, .io_timeout = 2s}
};

input << "request\n" << std::flush;
std::string reply;
std::getline(output, reply);
if (!input || !output) {
    // last_error() contém o erro nativo mais recente, quando houver.
}

auto finished = input.finish(); // transmite o buffer restante e envia EOF
if (!finished) throw std::runtime_error(finished.error().message());
auto status = child->wait(2s);
```

Esse padrão serve para um protocolo em que o filho lê uma solicitação, descarrega seu próprio buffer de resposta e volta a ler. Para entrada e saídas grandes e independentes, `communicate()` mantém os três canais avançando juntos. Esperar uma resposta de stdout enquanto o filho bloqueia em stderr continua sendo um problema do protocolo; `iostream` não resolve essa coordenação.

## Propriedade e concorrência

`take_stdin`, `take_stdout` e `take_stderr` transferem o endpoint. O processo deixa de possuir aquele canal; um `communicate()` posterior só consegue operar os endpoints que permaneceram com ele. Um endpoint entregue ao adaptador deve ser coordenado pelo chamador.

Os wrappers não permitem cópia nem movimento. Isso mantém estáveis os ponteiros internos de `std::streambuf` e a associação entre o buffer e o stream. O próprio processo continua responsável pelo ciclo de vida do filho. O adaptador fecha apenas seu endpoint.

É possível usar um stream de entrada e outro de saída em threads distintas. Acessar o mesmo stream ou buffer simultaneamente requer sincronização externa, conforme [iostreams.threadsafety](https://eel.is/c++draft/iostreams.threadsafety). Não há mutex em cada operação do adaptador.

## Buffering e caminho de dados

| Operação | Comportamento do protótipo |
|---|---|
| Entrada padrão | Buffer de 8 KiB, com leitura antecipada. |
| `peek()` | Reutiliza o byte disponível sem consumi-lo. |
| `read()` grande | Esvazia bytes já armazenados e lê diretamente para o buffer do consumidor quando possível. |
| `unget()` | Pelo menos um byte de recuo é preservado entre recargas e após uma leitura direta. |
| `readsome()` | Usa somente os bytes já disponíveis no buffer; pode retornar zero mesmo que o pipe nativo contenha dados. |
| Saída padrão | Sem buffer adicional; `xsputn` escreve blocos, tratando escritas parciais. |
| Saída com `buffer_size > 0` | Agrupa pequenas inserções e envia blocos grandes diretamente quando o buffer está vazio. |
| `flush()` | Transmite somente o buffer do adaptador; não fecha stdin. |
| `finish()` / `close()` | Tenta transmitir o buffer restante e fecha o endpoint, inclusive se a transmissão falhar. |

O padrão de saída sem buffer evita reter silenciosamente bytes em pequenas mensagens de protocolo. Para várias inserções pequenas com `operator<<`, um buffer de 8 KiB reduz chamadas ao sistema; o chamador deve executar `flush` ao terminar cada mensagem ou `finish` ao terminar a entrada. A escolha entre esses dois modos depende da granularidade das operações, e os benchmarks do projeto devem ser usados para comparar cargas representativas.

O adaptador usa exclusivamente `char`, preservando bytes NUL e valores de 0 a 255. Ele não aplica conversão de UTF-8, tradução de quebra de linha, nem locales ao transporte. As operações formatadas de `iostream` continuam usando seu locale normalmente. Os buffers são alocados uma vez por adaptador; o tamanho pode ser configurado na construção.

Os pontos de extensão e as condições de `underflow`, `xsgetn`, `xsputn` e `overflow` são descritos em [streambuf.virt.get](https://eel.is/c++draft/streambuf.virt.get) e [streambuf.virt.put](https://eel.is/c++draft/streambuf.virt.put). O comportamento de `in_avail()` está em [streambuf.pub.get](https://eel.is/c++draft/streambuf.pub.get). Esses contratos permitem otimizar transferências em bloco sem alterar a interface de stream.

## EOF, falhas, timeout e cancelamento

Uma leitura nativa com retorno zero representa EOF. Uma falha nativa lança `std::system_error` dentro do buffer e registra o `error` correspondente em `last_error()`. As operações do stream aplicam o contrato normal de `badbit` e da máscara `exceptions()`: sem exceções habilitadas, o chamador inspeciona o estado; com `exceptions(std::ios::badbit)`, recebe a exceção. Uma falha em `sync()` retorna -1 e `flush()` define `badbit`; o código nativo permanece em `last_error()`.

Essas regras seguem [istream.unformatted](https://eel.is/c++draft/istream.unformatted) e [ostream.unformatted](https://eel.is/c++draft/ostream.unformatted). O teste distingue uma falha de endpoint fechado de um EOF legítimo, inclusive quando a máscara pede exceções.

`io_timeout` e `stop` são repassados a cada operação nativa. O timeout é reiniciado a cada `read_some`/`write_some`; ele não estabelece um prazo global para `getline`, uma extração formatada, várias inserções ou um protocolo inteiro. Um produtor que entregue poucos bytes repetidamente pode manter uma extração em andamento. Para um prazo global de execução e drenagem, use `communicate()`.

`last_error()` conserva a falha nativa mais recente. Limpar os bits do stream com `clear()` não apaga esse histórico. `finish()` e `close()` retornam `result<void>` e não alteram a máscara nem os bits de estado do stream: seu resultado deve ser verificado diretamente. Eles tentam descarregar o buffer e sempre fecham o endpoint. Se o stream já estiver em estado de falha, também retornam a falha nativa anterior ou um `io_error` genérico quando não houver erro nativo registrado. Isso permite descobrir uma falha anterior de escrita sem buffer ao verificar a finalização. Se o consumidor tiver reconhecido a falha com `clear()` e o stream estiver em bom estado, o histórico em `last_error()` não impede uma finalização bem-sucedida. Ao fechar a entrada por `pipe_istream::close()`, bytes antecipadamente lidos são descartados.

## Destruição e limites

O destrutor de `pipe_ostream` fecha o endpoint sem tentar descarregar o buffer opcional. Isso evita introduzir uma escrita que possa bloquear durante a destruição; bytes que ainda estiverem nesse buffer são descartados. No padrão sem buffer, não há bytes pendentes no adaptador. A conclusão que precisa reportar falhas deve chamar `finish()` explicitamente.

Os destruidores de `std::basic_ostream` e `std::basic_streambuf` não fornecem um descarregamento automático para um buffer derivado: veja [ostream.cons](https://eel.is/c++draft/ostream.cons) e [streambuf.cons](https://eel.is/c++draft/streambuf.cons). O comportamento acima é deliberado e faz parte do contrato do protótipo.

Seeking não é suportado. O adaptador é bloqueante e não oferece integração com um event loop. Não há `wchar_t`, detecção de encoding, manipulação de terminal, nem coordenação automática com stderr. Para processos persistentes, o consumidor mantém um leitor ativo para cada canal que possa produzir dados; para execuções finitas, o pump de `communicate()` já concentra essa responsabilidade.

## Verificação incluída

`tests/iostream_tests.cpp` usa o mesmo executável filho C++ que os testes do núcleo. Os oito cenários passaram no build Release local com GCC 14.2. Eles cobrem formatação e leitura de linhas atravessando recargas, `peek` e `unget`, pedido/resposta com `flush` sem fechar stdin, transferência binária de mais de 1 MiB com escritor e leitor concorrentes, distinção entre erro e EOF, máscara de exceções, timeout, cancelamento, pipe quebrado e a política explícita do destrutor. O teste de escrita após `close()` verifica também o modo com buffer, no qual `sputc()` normalmente poderia aceitar um byte sem chamar uma função virtual.

`bench/iostream.cpp` compara transporte direto, escrita em bloco por stream e pequenas inserções com dois tamanhos de buffer. Metodologia, resultados e limites estão em `iostream-benchmark.md`.
