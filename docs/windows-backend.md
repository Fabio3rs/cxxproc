# Backend Windows: decisões a partir das APIs nativas

Esta nota registra o desenho do backend Windows do protótipo. A validação de
runtime depende de executar os testes em Windows; uma compilação cruzada não
valida as regras de herança, cancelamento e EOF em execução.

## Pipes e execução simultânea

`CreatePipe` oferece uma implementação pequena de pipes anônimos, mas a
documentação exclui E/S overlapped e informa que seu parâmetro `lpOverlapped` é
ignorado. Usar esses pipes com E/S bloqueante exigiria leitores/escritor em
threads separadas para manter os três canais progredindo. Para o protótipo,
escolhemos pares de named pipes locais com nome interno exclusivo:

- A ponta do pai é criada com `FILE_FLAG_OVERLAPPED`.
- A ponta entregue ao filho é aberta sem esse flag, preservando o comportamento
  síncrono esperado pelos descritores padrão de programas comuns.
- O modo de dados é `PIPE_TYPE_BYTE`; o kernel não fornece linhas nem mensagens.
- `PIPE_WAIT` é combinado com overlapped. `PIPE_NOWAIT` tem uma finalidade
  histórica distinta e a própria documentação desaconselha tratá-lo como E/S
  assíncrona.
- O pai aguarda eventos separados para stdin, stdout, stderr e o processo.
  Esse conjunto pequeno cabe em `WaitForMultipleObjects` sem IOCP.

O `communicate` mantém no máximo uma operação pendente por canal, reutiliza seus
buffers e executa callbacks no mesmo thread que chamou a função. Esse desenho
evita threads por canal. A API continua bloqueante para o chamador enquanto seu
laço interno progride todos os canais.

Fontes oficiais:

- [Anonymous Pipe Operations](https://learn.microsoft.com/en-us/windows/win32/ipc/anonymous-pipe-operations)
- [Synchronous and Overlapped Pipe I/O](https://learn.microsoft.com/en-us/windows/win32/ipc/synchronous-and-overlapped-input-and-output)
- [CreateNamedPipeW](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-createnamedpipew)
- [ConnectNamedPipe](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-connectnamedpipe)
- [WaitForMultipleObjects](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitformultipleobjects)

## Cancelamento e vida útil

`CancelIoEx` solicita o cancelamento, mas não aguarda sua conclusão. O buffer e
a estrutura `OVERLAPPED` devem permanecer vivos até a operação terminar. Em
todos os caminhos de saída, o backend precisa cancelar as operações pendentes e
recolher seus resultados com `GetOverlappedResult` antes de liberar a memória ou
fechar os eventos.

O timeout limita a espera de trabalho normal. Depois de timeout, cancelamento
ou limite de captura com política de término, o protótipo encerra e aguarda o
filho direto, recolhe até 16 rodadas prontas de saída e fecha os canais. Ele não
acrescenta a tolerância normal de drenagem a um timeout já vencido. O
recolhimento de cancelamento e a confirmação de término do processo ainda
dependem do kernel; não se promete um limite de latência de tempo real. A
documentação também permite que uma operação termine normalmente enquanto o
cancelamento está sendo solicitado.

EOF do pipe e término do processo são eventos diferentes. Descendentes podem
reter um handle de escrita mesmo depois de o processo direto terminar. Uma
política de tempo de drenagem após o término impede uma espera indefinida nessa
situação, preservando no resultado a indicação de saída incompleta.

Fontes oficiais:

- [CancelIoEx](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex)
- [Canceling Pending I/O Operations](https://learn.microsoft.com/en-us/windows/win32/fileio/canceling-pending-i-o-operations)
- [GetOverlappedResult](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-getoverlappedresult)
- [ReadFile](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-readfile)
- [WriteFile](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-writefile)

## Herança de handles e ambiente

`STARTUPINFOEXW` com `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` restringe os handles
entregues ao processo criado. Os handles da lista ainda precisam estar marcados
como herdáveis, e a chamada de `CreateProcessW` deve usar
`bInheritHandles=TRUE`. O pai fecha suas cópias das pontas do filho assim que a
criação termina. Isso é necessário para que EOF e pipe quebrado sejam
observáveis.

O bloco de ambiente é construído separadamente a partir de
`GetEnvironmentStringsW`, quando a herança é solicitada. Os ajustes usam nomes
sem distinção entre maiúsculas e minúsculas, preservam entradas internas como
`=C:`, ordenam as entradas e terminam o bloco com dois caracteres NUL.
`CREATE_UNICODE_ENVIRONMENT` identifica o bloco UTF-16. Nenhuma alteração do
ambiente global do pai é necessária.

Fontes oficiais:

- [UpdateProcThreadAttribute](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute)
- [CreateProcessW](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-createprocessw)
- [Environment Variables](https://learn.microsoft.com/en-us/windows/win32/procthread/environment-variables)
- [CompareStringOrdinal](https://learn.microsoft.com/en-us/windows/win32/api/stringapiset/nf-stringapiset-comparestringordinal)

## Argumentos, nomes e limites

`CreateProcessW` recebe uma linha de comando mutável. O vetor de argumentos da
API C++ é serializado segundo as regras do CRT Microsoft, incluindo argumentos
vazios, espaços, aspas e barras invertidas imediatamente anteriores a aspas ou
ao delimitador final. Programas que implementam seu próprio parser podem usar
outra convenção. Scripts `.cmd` e `.bat` requerem um interpretador explícito.

Os nomes internos dos pipes não fazem parte da API pública. Usamos acesso local,
instância única, nomes gerados por `BCryptGenRandom` e uma DACL que concede
acesso apenas ao SID do usuário efetivo. O descritor padrão de named pipes
concederia leitura a Everyone e ao usuário anônimo. Isso não tenta criar uma
fronteira de isolamento contra outro processo da mesma conta.

A busca de executáveis usa o `PATH` do ambiente final do filho, incluindo
substituições da chamada. Entradas vazias e relativas são resolvidas contra
`cwd`; um nome sem extensão recebe `.exe`. `PATH` ausente resulta em erro de
arquivo não encontrado. Não há pesquisa por `PATHEXT` nem pesquisa adicional
implícita pelo `PATH` do pai. Caminhos relativos a uma unidade, como `C:tool`,
são rejeitados por sua dependência de estado implícito da unidade; use um
caminho absoluto ou relativo comum. Arquivos de redirecionamento relativos
também são resolvidos contra `cwd`.

Para `inherit`, o protótipo duplica o handle padrão do pai e herda apenas a
cópia. Se o processo do pai não possui um handle padrão, o fluxo recebe `NUL`.
A política de encerramento atua sobre o filho direto. Descendentes não são
automaticamente encerrados, pois não usamos Job Objects neste protótipo.

`FlushFileBuffers` não implementa o contrato desejado de `ostream::flush`: na
ponta de servidor de um named pipe, ele pode aguardar o cliente consumir os
bytes. O adaptador `iostream` apenas transfere seu buffer ao backend.

O código de saída do Windows tem 32 bits sem sinal. O estado de término é
determinado aguardando o handle do processo, pois 259, também usado por
`STILL_ACTIVE`, pode ser um código final legítimo.

O fechamento normal usa `CloseHandle`, sem reutilização de instância e sem
`DisconnectNamedPipe`. Essa última operação descarta explicitamente os bytes
que o cliente ainda não leu. A suíte em Windows deve verificar particularmente
o último bloco de stdin seguido de fechamento, inclusive quando o filho demora
a iniciar a leitura; uma compilação cruzada não demonstra essa propriedade.

Fontes oficiais:

- [Parsing C Command-Line Arguments](https://learn.microsoft.com/en-us/cpp/c-language/parsing-c-command-line-arguments?view=msvc-170)
- [Named Pipe Security and Access Rights](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights)
- [FlushFileBuffers](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-flushfilebuffers)
- [Terminating a Process](https://learn.microsoft.com/en-us/windows/win32/procthread/terminating-a-process)
- [DisconnectNamedPipe](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-disconnectnamedpipe)
