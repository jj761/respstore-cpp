# Benchmark results

Raw output of the runs quoted in the README. Produced on 2026-12-08.

## Full matrix (benchmarks/bench.py, final code)

Machine: CPU: 12th Gen Intel(R) Core(TM) i7-1255U, 6 logical cores; Kernel: 6.6.87.2-microsoft-standard-WSL2 (WSL2); Redis: 7.0.15

redis-benchmark, 50 clients, 64-byte values, random keys (-r 100000), median of 3 interleaved runs. Requests per test: 200000 (20000 with appendfsync always). Values are requests per second; the ratio column is respstore / Redis.

| fsync | pipeline | command | respstore | Redis | ratio |
|---|---|---|---:|---:|---:|
| no | 1 | SET | 30455 | 29274 | 1.04 |
| no | 1 | GET | 31481 | 30746 | 1.02 |
| no | 1 | INCR | 24894 | 28027 | 0.89 |
| no | 1 | LPUSH | 33636 | 31944 | 1.05 |
| no | 1 | ZADD | 25634 | 24534 | 1.04 |
| no | 16 | SET | 155400 | 193611 | 0.80 |
| no | 16 | GET | 262467 | 246305 | 1.07 |
| no | 16 | INCR | 180995 | 204290 | 0.89 |
| no | 16 | LPUSH | 215517 | 161681 | 1.33 |
| no | 16 | ZADD | 53079 | 75786 | 0.70 |
| everysec | 1 | SET | 27666 | 29351 | 0.94 |
| everysec | 1 | GET | 32289 | 30572 | 1.06 |
| everysec | 1 | INCR | 32410 | 26038 | 1.24 |
| everysec | 1 | LPUSH | 31250 | 24873 | 1.26 |
| everysec | 1 | ZADD | 19699 | 24534 | 0.80 |
| everysec | 16 | SET | 94742 | 113701 | 0.83 |
| everysec | 16 | GET | 193611 | 132275 | 1.46 |
| everysec | 16 | INCR | 94742 | 122324 | 0.77 |
| everysec | 16 | LPUSH | 128123 | 138026 | 0.93 |
| everysec | 16 | ZADD | 35549 | 71891 | 0.49 |
| always | 1 | SET | 2156 | 2216 | 0.97 |
| always | 1 | GET | 20000 | 28490 | 0.70 |
| always | 1 | INCR | 2435 | 2116 | 1.15 |
| always | 1 | LPUSH | 2322 | 2568 | 0.90 |
| always | 1 | ZADD | 2208 | 2010 | 1.10 |
| always | 16 | SET | 32000 | 30769 | 1.04 |
| always | 16 | GET | 357143 | 173913 | 2.05 |
| always | 16 | INCR | 32841 | 30912 | 1.06 |
| always | 16 | LPUSH | 43011 | 37244 | 1.15 |
| always | 16 | ZADD | 30488 | 33113 | 0.92 |

## Group commit, before (benchmarks/bench.py --policies always --always-requests 2000, previous commit)


redis-benchmark, 50 clients, 64-byte values, random keys (-r 100000), median of 3 interleaved runs. Requests per test: 200000 (2000 with appendfsync always). Values are requests per second; the ratio column is respstore / Redis.

| fsync | pipeline | command | respstore | Redis | ratio |
|---|---|---|---:|---:|---:|
| always | 1 | SET | 109 | 2656 | 0.04 |
| always | 1 | GET | 17857 | 16949 | 1.05 |
| always | 1 | INCR | 81 | 2503 | 0.03 |
| always | 1 | LPUSH | 88 | 2594 | 0.03 |
| always | 1 | ZADD | 113 | 2635 | 0.04 |
| always | 16 | SET | 98 | 22989 | 0.00 |
| always | 16 | GET | 400000 | 117647 | 3.40 |
| always | 16 | INCR | 98 | 24390 | 0.00 |
| always | 16 | LPUSH | 110 | 19048 | 0.01 |
| always | 16 | ZADD | 101 | 21978 | 0.00 |

## Group commit, after (same command, final code)


redis-benchmark, 50 clients, 64-byte values, random keys (-r 100000), median of 3 interleaved runs. Requests per test: 200000 (2000 with appendfsync always). Values are requests per second; the ratio column is respstore / Redis.

| fsync | pipeline | command | respstore | Redis | ratio |
|---|---|---|---:|---:|---:|
| always | 1 | SET | 2123 | 2099 | 1.01 |
| always | 1 | GET | 21277 | 19802 | 1.07 |
| always | 1 | INCR | 2064 | 2064 | 1.00 |
| always | 1 | LPUSH | 2164 | 2075 | 1.04 |
| always | 1 | ZADD | 2008 | 2004 | 1.00 |
| always | 16 | SET | 18349 | 19231 | 0.95 |
| always | 16 | GET | 250000 | 222222 | 1.12 |
| always | 16 | INCR | 20833 | 20408 | 1.02 |
| always | 16 | LPUSH | 20619 | 26316 | 0.78 |
| always | 16 | ZADD | 29412 | 20000 | 1.47 |

## Pipeline depth sweep, parser before and after F19 (benchmarks/pipeline_sweep.sh)

appendfsync no, 50 clients, 64-byte values, fixed keys, median of 5 interleaved runs. Requests per second.

| depth | SET before | SET after | GET before | GET after |
|---:|---:|---:|---:|---:|
| 1 | 32723 | 33596 | 37054 | 34831 |
| 16 | 267023 | 205023 | 431034 | 578035 |
| 128 | 267738 | 365965 | 1215806 | 1126761 |
| 2048 | 133580 | 303178 | 303867 | 773426 |

Callgrind (valgrind --tool=callgrind, redis-benchmark -c 10 -n 100000 -P 2048 -t set,get): about 92,481 instructions per request before, 93.8% of them in memmove; about 6,143 after, 8.4% in memmove.
