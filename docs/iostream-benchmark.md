# Benchmark do adaptador iostream

Execução local de 2026-12-13, Linux x86-64, GCC 14.2, CMake Release. Os valores brutos estão em `iostream-benchmark.csv`.

```sh
cmake --build build --target cxxproc_iostream_bench
./build/cxxproc_iostream_bench ./build/cxxproc_test_child
```

Cada cenário tem uma execução de aquecimento e cinco execuções medidas. O cronômetro inclui criação do processo, transmissão, fechamento de stdin, leitura do contador emitido pelo filho e espera pelo término. O filho usa o modo `count` e informa quantos bytes recebeu; cada amostra valida esse número e o status de saída. A preparação do payload de entrada ocorre fora da medição. A alocação do adaptador e de seu buffer ocorre dentro dela.

| Cenário | Bytes | Mediana | Mínimo–máximo |
|---|---:|---:|---:|
| `pipe_writer.write_all`. bloco grande | 16.777.216 | 11,990 ms | 7,200–18,891 ms |
| `ostream.write`. buffer 0 | 16.777.216 | 19,127 ms | 7,103–46,600 ms |
| `ostream.write`. buffer 8192 | 16.777.216 | 8,870 ms | 7,149–9,259 ms |
| `pipe_writer.write_all`. registros pré-formatados | 105.386 | 1,581 ms | 1,415–4,903 ms |
| Vários `operator<<`. buffer 0 | 105.386 | 20,460 ms | 18,986–21,714 ms |
| Vários `operator<<`. buffer 8192 | 105.386 | 1,605 ms | 1,522–2,033 ms |

Na carga de pequenas inserções, agrupar as escritas reduziu a mediana em aproximadamente 12,7 vezes. Os dois cenários fazem a mesma formatação de 4.096 registros dentro da região medida; somente o tamanho do buffer muda. A comparação com registros pré-formatados serve como referência do custo de transporte, pois esse terceiro cenário não inclui a formatação.

Os resultados de blocos grandes tiveram variância suficiente para impedir uma conclusão sobre pequenas diferenças entre o transporte direto e o adaptador. O intervalo do caso direto é amplo; os valores não demonstram uma vantagem intrínseca de `iostream`. Esses números vêm de um ambiente compartilhado, sem afinidade de CPU, isolamento de carga ou controle de frequência. Não são uma previsão de desempenho em outro computador nem uma comparação entre sistemas operacionais.

O código do adaptador tem dois caminhos que ajudam a interpretar a medição: `xsputn()` transmite um bloco grande diretamente quando não existem bytes pendentes; o buffer opcional agrupa inserções pequenas antes de chamar a API nativa. Portanto, a escolha de buffer deve acompanhar o padrão de escrita. Para medir latência de protocolo, seria necessário um benchmark diferente, com requisição, `flush()` e resposta a cada iteração.
