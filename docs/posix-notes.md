# Backend Linux: decisões e limites

## Escopo implementado

O backend usa Linux e glibc 2.34 ou posterior. A interface pública é independente
de tipos POSIX; o arquivo de implementação mantém `pid_t`, descritores, `pollfd`
e estruturas de `posix_spawn` privados ao módulo.

Cada pipe é criado com `pipe2(O_CLOEXEC)`. Apenas a ponta utilizada pelo pai recebe
`O_NONBLOCK`; os descritores 0, 1 e 2 do filho continuam síncronos. Todos os
descritores internos são movidos para valores a partir de 3, inclusive quando o
chamador tem um dos streams padrão fechado. As ações de spawn duplicam as fontes
para 0/1/2 e depois executam `posix_spawn_file_actions_addclosefrom_np(3)`.
Descritores estranhos à biblioteca não vazam para o executável.

`posix_spawn` recebe argumentos separados, ambiente construído em memória e ação
de mudança de diretório. Não há shell implícito. Um script executável com shebang
continua seguindo as regras normais do kernel. Um arquivo sem formato executável
não recebe uma tentativa automática por `/bin/sh`.

## Caminhos e ambiente

- `command.args` exclui `argv[0]`; a biblioteca preenche este com `program`.
- `cwd`, quando relativo, é relativo ao diretório atual do pai na chamada.
- Caminhos relativos do programa e de arquivos de redirecionamento usam o cwd
  efetivo do filho.
- Nomes simples pesquisam o `PATH` do ambiente efetivo do filho. Se `PATH` estiver
  ausente, a pesquisa falha. `PATH=""` ou uma entrada vazia representa o cwd.
- `search_path=false` interpreta até um nome simples como caminho relativo.
- A resolução faz consultas ao sistema de arquivos antes de `posix_spawn`; não
  constitui uma garantia contra substituição concorrente do executável.
- A biblioteca não muda `environ`, `cwd` ou a disposição global de sinais.
  O aplicativo precisa sincronizar suas próprias chamadas concorrentes de
  `setenv`, `putenv`, `unsetenv` e `chdir` com chamadas que capturam esses estados.

## Pump de I/O

`communicate` multiplexa stdin, stdout e stderr no thread chamador. `poll` também
observa o descritor obtido por `pidfd_open`, quando disponível, e um `eventfd`
acionado pelo `stop_token`. Assim, o caminho comum não precisa de threads leitoras
nem de consultas periódicas para detectar saída ou cancelamento. Se `pidfd_open`
estiver indisponível, o backend conserva a funcionalidade verificando `waitpid`
a cada no máximo 20 ms enquanto o filho está ativo.

Cada passagem lê um número limitado de chunks por stream. Essa quota permite
atender o outro canal e verificar o prazo mesmo quando um produtor escreve
continuamente. O buffer de transferência é reutilizado. Captura e callback são
opções independentes: desativar captura evita guardar a saída inteira; limitar
captura continua drenando o pipe por padrão.

`POLLHUP` não significa que todos os bytes foram consumidos: a leitura prossegue
até `read` retornar zero. Escritas parciais preservam o cursor da entrada.
`EINTR` retorna ao loop sem reiniciar o prazo. `EPIPE` fecha a entrada e marca
`stdin_closed_early`; a saída ainda é drenada.

Para proteger a escrita de `SIGPIPE`, o backend bloqueia esse sinal somente no
thread que escreve, preserva um sinal previamente pendente, consome o sinal novo
quando a escrita produz `EPIPE` e restaura a máscara. Isso custa chamadas de
sistema por escrita, uma escolha explícita para não alterar a disposição global
do aplicativo. O caminho de captura de saída não precisa desse trabalho.

## Propriedade, prazo e falhas

A propriedade cobre **o filho direto**. Destruição e atribuição por movimento
encerram e recolhem um filho ainda possuído. Não há `detach`, criação de sessão,
controle de grupo ou garantia sobre descendentes. Aplicativos não devem recolher
estes filhos por conta própria, por exemplo com um handler que chama
`waitpid(-1, ...)`.

Um prazo de `communicate` começa na entrada do método; criação do processo fica
fora dele. Cancelamento, estouro com política `terminate` e prazo expirado matam
e recolhem o filho direto, drenam uma quantidade limitada já disponível e fecham
as pontas restantes. O retorno preserva os bytes e contadores já obtidos. O prazo
não é uma garantia de tempo real: callbacks, escalonamento do SO e a recolha de
um processo em estado não interrompível podem atrasar o retorno.

Depois da saída normal, outro processo pode manter uma ponta herdada aberta.
`post_exit_drain_timeout`, por padrão 250 ms, limita essa espera e informa
`drain_timeout` com `output_incomplete`. Isso não encerra descendentes.

`wait` não drena pipes e um timeout de `wait` deixa o processo possuído. Leituras e
escritas manuais oferecem timeout e cancelamento por operação. O consumidor deve
evitar esperar a saída do filho enquanto deixa um pipe de saída cheio.

## Fontes primárias

Consultadas em 2026-12-13:

- [posix_spawn(3)](https://man7.org/linux/man-pages/man3/posix_spawn.3.html): ações
  de arquivos, ambiente, processo filho e implementação glibc.
- [pipe(2)](https://man7.org/linux/man-pages/man2/pipe.2.html) e
  [pipe(7)](https://man7.org/linux/man-pages/man7/pipe.7.html): criação, capacidade,
  EOF, nonblocking e `SIGPIPE`.
- [poll(2)](https://man7.org/linux/man-pages/man2/poll.2.html): prontidão,
  `POLLHUP`, erros e timeout.
- [pidfd_open(2)](https://man7.org/linux/man-pages/man2/pidfd_open.2.html) e
  [pidfd_send_signal(2)](https://man7.org/linux/man-pages/man2/pidfd_send_signal.2.html):
  referência estável ao filho, polling e sinalização.
- [eventfd(2)](https://man7.org/linux/man-pages/man2/eventfd.2.html): notificação
  consumida pelo mesmo loop de espera.
- [pthread_sigmask(3)](https://man7.org/linux/man-pages/man3/pthread_sigmask.3.html)
  e [sigtimedwait(2)](https://man7.org/linux/man-pages/man2/sigtimedwait.2.html):
  máscara por thread e consumo de sinal pendente.
- [close(2)](https://man7.org/linux/man-pages/man2/close.2.html): motivo para
  não repetir `close` após erro em Linux.
- [wait(2)](https://man7.org/linux/man-pages/man2/waitpid.2.html): recolha e
  distinção entre código de saída e sinal.
- [exec(3)](https://man7.org/linux/man-pages/man3/exec.3.html): a pesquisa de
  `execvpe` usa o ambiente do chamador, motivando resolução explícita do PATH.
- [Commit glibc que adicionou addclosefrom_np](https://sourceware.org/pipermail/glibc-cvs/2021q3/073654.html):
  ação que fecha todos os descritores a partir de um limite.
