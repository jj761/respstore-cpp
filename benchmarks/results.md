# Benchmark results

Raw output of the runs quoted in the README. Produced on 2026-12-08.

## Full matrix (benchmarks/bench.py, before F22)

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

## AOF write batching (F22): CPU time and system calls per request

Each line is one run of redis-benchmark (400,000 requests, 50 clients, 64-byte values, random keys out of 100,000, pipeline 16, one command) against a fresh server. user_us and sys_us are the server process's user and kernel CPU time per request, from `/proc/<pid>/stat`; reads and writes are its read-class and write-class system calls per request, from `/proc/<pid>/io` (`syscr`, `syscw`). respstore receives with `recv()` and replies with `send()`, which these counters do not include, so its writes are the AOF writes only; Redis uses `read()` and `write()` on sockets, so its counts include replies. Runs alternate: before (previous commit), after (F22), Redis.

```
before respstore set   no       P16 rps=  159936 user_us/req=2.98 sys_us/req=2.65 reads/req=0.000 writes/req=1.000
after  respstore set   no       P16 rps=  193237 user_us/req=2.98 sys_us/req=1.50 reads/req=0.000 writes/req=0.062
       redis     set   no       P16 rps=  155400 user_us/req=4.10 sys_us/req=1.75 reads/req=0.063 writes/req=0.065
before respstore set   no       P16 rps=  187882 user_us/req=2.98 sys_us/req=2.12 reads/req=0.000 writes/req=1.000
after  respstore set   no       P16 rps=  226116 user_us/req=2.67 sys_us/req=1.32 reads/req=0.000 writes/req=0.062
       redis     set   no       P16 rps=  226757 user_us/req=2.90 sys_us/req=1.18 reads/req=0.063 writes/req=0.065
before respstore set   no       P16 rps=  188413 user_us/req=2.75 sys_us/req=2.05 reads/req=0.000 writes/req=1.000
after  respstore set   no       P16 rps=  238806 user_us/req=2.48 sys_us/req=1.25 reads/req=0.000 writes/req=0.062
       redis     set   no       P16 rps=  117578 user_us/req=3.40 sys_us/req=1.10 reads/req=0.063 writes/req=0.065
before respstore incr  no       P16 rps=  238521 user_us/req=1.98 sys_us/req=1.80 reads/req=0.000 writes/req=1.000
after  respstore incr  no       P16 rps=  236267 user_us/req=2.02 sys_us/req=1.40 reads/req=0.000 writes/req=0.062
       redis     incr  no       P16 rps=  275862 user_us/req=2.35 sys_us/req=1.07 reads/req=0.063 writes/req=0.065
before respstore incr  no       P16 rps=  231214 user_us/req=2.12 sys_us/req=1.93 reads/req=0.000 writes/req=1.000
after  respstore incr  no       P16 rps=  248139 user_us/req=2.20 sys_us/req=1.18 reads/req=0.000 writes/req=0.062
       redis     incr  no       P16 rps=  352423 user_us/req=2.20 sys_us/req=0.62 reads/req=0.063 writes/req=0.065
before respstore incr  no       P16 rps=  201918 user_us/req=2.33 sys_us/req=1.93 reads/req=0.000 writes/req=1.000
after  respstore incr  no       P16 rps=  334728 user_us/req=1.85 sys_us/req=1.00 reads/req=0.000 writes/req=0.062
       redis     incr  no       P16 rps=  292612 user_us/req=2.45 sys_us/req=0.80 reads/req=0.063 writes/req=0.065
before respstore zadd  no       P16 rps=   45767 user_us/req=15.95 sys_us/req=5.15 reads/req=0.000 writes/req=1.000
after  respstore zadd  no       P16 rps=   48485 user_us/req=13.85 sys_us/req=2.73 reads/req=0.000 writes/req=0.062
       redis     zadd  no       P16 rps=  112899 user_us/req=7.08 sys_us/req=1.10 reads/req=0.063 writes/req=0.065
before respstore zadd  no       P16 rps=   50019 user_us/req=15.65 sys_us/req=3.98 reads/req=0.000 writes/req=1.000
after  respstore zadd  no       P16 rps=   54488 user_us/req=15.07 sys_us/req=2.83 reads/req=0.000 writes/req=0.062
       redis     zadd  no       P16 rps=   91764 user_us/req=8.95 sys_us/req=1.12 reads/req=0.063 writes/req=0.065
before respstore zadd  no       P16 rps=   47699 user_us/req=13.18 sys_us/req=3.73 reads/req=0.000 writes/req=1.000
after  respstore zadd  no       P16 rps=   45316 user_us/req=17.65 sys_us/req=3.33 reads/req=0.000 writes/req=0.062
       redis     zadd  no       P16 rps=   81169 user_us/req=9.72 sys_us/req=2.52 reads/req=0.063 writes/req=0.065
before respstore set   everysec P16 rps=  138792 user_us/req=3.35 sys_us/req=2.77 reads/req=0.000 writes/req=1.000
after  respstore set   everysec P16 rps=  169133 user_us/req=3.08 sys_us/req=1.75 reads/req=0.000 writes/req=0.062
       redis     set   everysec P16 rps=  207577 user_us/req=3.60 sys_us/req=1.07 reads/req=0.063 writes/req=0.065
before respstore set   everysec P16 rps=  175824 user_us/req=3.17 sys_us/req=2.02 reads/req=0.000 writes/req=1.000
after  respstore set   everysec P16 rps=  179051 user_us/req=2.77 sys_us/req=1.85 reads/req=0.000 writes/req=0.062
       redis     set   everysec P16 rps=  177148 user_us/req=3.92 sys_us/req=1.23 reads/req=0.063 writes/req=0.065
before respstore set   everysec P16 rps=  112202 user_us/req=3.08 sys_us/req=2.20 reads/req=0.000 writes/req=1.000
after  respstore set   everysec P16 rps=  182399 user_us/req=2.77 sys_us/req=1.98 reads/req=0.000 writes/req=0.062
       redis     set   everysec P16 rps=  185099 user_us/req=3.58 sys_us/req=1.12 reads/req=0.063 writes/req=0.065
before respstore incr  everysec P16 rps=  175747 user_us/req=2.38 sys_us/req=2.62 reads/req=0.000 writes/req=1.000
after  respstore incr  everysec P16 rps=  255918 user_us/req=2.12 sys_us/req=0.95 reads/req=0.000 writes/req=0.062
       redis     incr  everysec P16 rps=  184928 user_us/req=3.08 sys_us/req=1.38 reads/req=0.063 writes/req=0.065
before respstore incr  everysec P16 rps=  207577 user_us/req=2.17 sys_us/req=1.80 reads/req=0.000 writes/req=1.000
after  respstore incr  everysec P16 rps=  225734 user_us/req=2.27 sys_us/req=1.23 reads/req=0.000 writes/req=0.062
       redis     incr  everysec P16 rps=  292826 user_us/req=2.30 sys_us/req=0.80 reads/req=0.063 writes/req=0.065
before respstore incr  everysec P16 rps=  197433 user_us/req=2.48 sys_us/req=1.98 reads/req=0.000 writes/req=1.000
after  respstore incr  everysec P16 rps=  237530 user_us/req=2.17 sys_us/req=1.43 reads/req=0.000 writes/req=0.062
       redis     incr  everysec P16 rps=  131622 user_us/req=3.60 sys_us/req=2.12 reads/req=0.063 writes/req=0.065
before respstore zadd  everysec P16 rps=   18252 user_us/req=29.80 sys_us/req=12.25 reads/req=0.000 writes/req=1.000
after  respstore zadd  everysec P16 rps=   29893 user_us/req=23.23 sys_us/req=6.80 reads/req=0.000 writes/req=0.062
       redis     zadd  everysec P16 rps=   50800 user_us/req=12.00 sys_us/req=2.23 reads/req=0.063 writes/req=0.065
before respstore zadd  everysec P16 rps=   21732 user_us/req=26.30 sys_us/req=11.70 reads/req=0.000 writes/req=1.000
after  respstore zadd  everysec P16 rps=   37071 user_us/req=17.50 sys_us/req=4.10 reads/req=0.000 writes/req=0.062
       redis     zadd  everysec P16 rps=   79067 user_us/req=9.32 sys_us/req=2.25 reads/req=0.063 writes/req=0.065
before respstore zadd  everysec P16 rps=   31092 user_us/req=22.82 sys_us/req=6.05 reads/req=0.000 writes/req=1.000
after  respstore zadd  everysec P16 rps=   34542 user_us/req=20.70 sys_us/req=6.00 reads/req=0.000 writes/req=0.062
       redis     zadd  everysec P16 rps=   59119 user_us/req=10.28 sys_us/req=2.05 reads/req=0.063 writes/req=0.065
```

Callgrind, previous commit (`valgrind --tool=callgrind`, redis-benchmark -c 50 -n 200000 -P 16 -r 100000 -d 64, appendfsync no, startup cost subtracted): SET about 8,200 instructions per request for respstore and about 10,500 for Redis; ZADD about 9,900 for respstore and about 12,700 for Redis.

## bench.py on the evening of F22 (not usable)

During these runs a Docker workload with its own load generator was running in the same WSL2 virtual machine. `vmstat` showed 25 to 95% of the CPU in use with neither server running, and swapping. Results swung by more than 2x between runs for both servers, including on GET, which F22 does not change. They are kept here as a record, not quoted as results.

`benchmarks/bench.py --policies no,everysec --pipelines 16`, previous commit:

Machine: CPU: 12th Gen Intel(R) Core(TM) i7-1255U, 6 logical cores; Kernel: 6.6.87.2-microsoft-standard-WSL2 (WSL2); Redis: 7.0.15

redis-benchmark, 50 clients, 64-byte values, random keys (-r 100000), median of 3 interleaved runs. Requests per test: 200000 (20000 with appendfsync always). Values are requests per second; the ratio column is respstore / Redis.

| fsync | pipeline | command | respstore | Redis | ratio |
|---|---|---|---:|---:|---:|
| no | 16 | SET | 125549 | 102302 | 1.23 |
| no | 16 | GET | 235571 | 189036 | 1.25 |
| no | 16 | INCR | 185529 | 117786 | 1.58 |
| no | 16 | LPUSH | 152207 | 185701 | 0.82 |
| no | 16 | ZADD | 38197 | 77580 | 0.49 |
| everysec | 16 | SET | 112549 | 157729 | 0.71 |
| everysec | 16 | GET | 265604 | 387597 | 0.69 |
| everysec | 16 | INCR | 172861 | 223714 | 0.77 |
| everysec | 16 | LPUSH | 120773 | 199601 | 0.61 |
| everysec | 16 | ZADD | 43141 | 73611 | 0.59 |

Same command, F22:

Machine: CPU: 12th Gen Intel(R) Core(TM) i7-1255U, 6 logical cores; Kernel: 6.6.87.2-microsoft-standard-WSL2 (WSL2); Redis: 7.0.15

redis-benchmark, 50 clients, 64-byte values, random keys (-r 100000), median of 3 interleaved runs. Requests per test: 200000 (20000 with appendfsync always). Values are requests per second; the ratio column is respstore / Redis.

| fsync | pipeline | command | respstore | Redis | ratio |
|---|---|---|---:|---:|---:|
| no | 16 | SET | 134771 | 159363 | 0.85 |
| no | 16 | GET | 340716 | 184162 | 1.85 |
| no | 16 | INCR | 144823 | 120409 | 1.20 |
| no | 16 | LPUSH | 191388 | 195503 | 0.98 |
| no | 16 | ZADD | 36082 | 44287 | 0.81 |
| everysec | 16 | SET | 99800 | 173310 | 0.58 |
| everysec | 16 | GET | 236407 | 352734 | 0.67 |
| everysec | 16 | INCR | 157604 | 223464 | 0.71 |
| everysec | 16 | LPUSH | 315956 | 403226 | 0.78 |
| everysec | 16 | ZADD | 62383 | 118977 | 0.52 |

Full matrix, F22:

Machine: CPU: 12th Gen Intel(R) Core(TM) i7-1255U, 6 logical cores; Kernel: 6.6.87.2-microsoft-standard-WSL2 (WSL2); Redis: 7.0.15

redis-benchmark, 50 clients, 64-byte values, random keys (-r 100000), median of 3 interleaved runs. Requests per test: 200000 (20000 with appendfsync always). Values are requests per second; the ratio column is respstore / Redis.

| fsync | pipeline | command | respstore | Redis | ratio |
|---|---|---|---:|---:|---:|
| no | 1 | SET | 51760 | 35926 | 1.44 |
| no | 1 | GET | 38565 | 53634 | 0.72 |
| no | 1 | INCR | 48077 | 52812 | 0.91 |
| no | 1 | LPUSH | 52288 | 44843 | 1.17 |
| no | 1 | ZADD | 24056 | 30234 | 0.80 |
| no | 16 | SET | 176678 | 183993 | 0.96 |
| no | 16 | GET | 289436 | 314465 | 0.92 |
| no | 16 | INCR | 227531 | 409836 | 0.56 |
| no | 16 | LPUSH | 366300 | 404040 | 0.91 |
| no | 16 | ZADD | 68587 | 147929 | 0.46 |
| everysec | 1 | SET | 32798 | 41736 | 0.79 |
| everysec | 1 | GET | 28682 | 40266 | 0.71 |
| everysec | 1 | INCR | 35575 | 34734 | 1.02 |
| everysec | 1 | LPUSH | 35075 | 19867 | 1.77 |
| everysec | 1 | ZADD | 25967 | 18083 | 1.44 |
| everysec | 16 | SET | 123001 | 114155 | 1.08 |
| everysec | 16 | GET | 347826 | 150830 | 2.31 |
| everysec | 16 | INCR | 244200 | 96712 | 2.53 |
| everysec | 16 | LPUSH | 350877 | 189934 | 1.85 |
| everysec | 16 | ZADD | 40775 | 71942 | 0.57 |
| always | 1 | SET | 2290 | 2150 | 1.07 |
| always | 1 | GET | 23838 | 20942 | 1.14 |
| always | 1 | INCR | 1136 | 566 | 2.01 |
| always | 1 | LPUSH | 702 | 1908 | 0.37 |
| always | 1 | ZADD | 781 | 1240 | 0.63 |
| always | 16 | SET | 19782 | 9574 | 2.07 |
| always | 16 | GET | 298507 | 76046 | 3.93 |
| always | 16 | INCR | 16639 | 10466 | 1.59 |
| always | 16 | LPUSH | 11905 | 10911 | 1.09 |
| always | 16 | ZADD | 8351 | 19920 | 0.42 |

## AOF record encoding (F23): callgrind instructions per request

`benchmarks/callgrind_per_request.sh`, 200,000 requests, 50 clients, pipeline 16, random keys out of 100,000, appendfsync no. f22 is the build with F22, dev the build with F23.

```
command=set requests=200000 pipeline=16 clients=50
f22/respstore: 8319 instructions per request
dev/respstore: 5887 instructions per request
command=incr requests=200000 pipeline=16 clients=50
f22/respstore: 4945 instructions per request
dev/respstore: 3618 instructions per request
command=zadd requests=200000 pipeline=16 clients=50
f22/respstore: 10034 instructions per request
dev/respstore: 7306 instructions per request
```

Two repeated SET runs gave 8,319 and 8,317 before, 5,885 and 5,888 after. GET is not shown: on a fresh server every GET misses and replies nil, so it formats no length header and stays at 1,727 instructions. Redis 7.0.15 on the same SET and ZADD workloads, measured the same way (total instructions minus an idle run): about 10,500 for SET and about 12,700 for ZADD.

Inclusive cost of `aof_log` per SET, from the same profiles: 3,374 instructions before, 945 after; before, most of it was allocating, copying and freeing the temporary strings of `encode_bulk_string`. An intermediate build that only switched the AOF to the existing `append_resp_array` (still formatting headers with `snprintf`) measured 8,122 instructions per SET and 5,298 per INCR; in its profile `__vsnprintf_internal` was called 800,007 times (four length headers per SET record) at about 480 instructions per call, 24% of all instructions. Replacing `snprintf` with `std::to_chars` gave the numbers above.

## ZADD into a large sorted set

CPU time per request against the size of the set (same method as the F22 section: one redis-benchmark run of 400,000 ZADDs per line, 50 clients, pipeline 16, appendfsync no, scores and members drawn from `-r`; members_r=1000 ends with about 1,000 members, members_r=100000 with about 86,500). Build with F23. The machine was still partly busy (vmstat: 25 to 50% of the CPU in use by other work).

```
members_r=1000 respstore zadd  no       P16 rps=  512821 user_us/req=1.43 sys_us/req=0.55 reads/req=0.000 writes/req=0.062
members_r=1000 redis     zadd  no       P16 rps=  474496 user_us/req=1.77 sys_us/req=0.45 reads/req=0.063 writes/req=0.065
members_r=1000 respstore zadd  no       P16 rps=  488400 user_us/req=1.30 sys_us/req=0.72 reads/req=0.000 writes/req=0.062
members_r=1000 redis     zadd  no       P16 rps=  386847 user_us/req=2.05 sys_us/req=0.50 reads/req=0.063 writes/req=0.065
members_r=1000 respstore zadd  no       P16 rps=  600601 user_us/req=1.18 sys_us/req=0.55 reads/req=0.000 writes/req=0.062
members_r=1000 redis     zadd  no       P16 rps=  265076 user_us/req=3.00 sys_us/req=0.68 reads/req=0.063 writes/req=0.065
members_r=100000 respstore zadd  no       P16 rps=   92743 user_us/req=8.45 sys_us/req=1.80 reads/req=0.000 writes/req=0.062
members_r=100000 redis     zadd  no       P16 rps=  115141 user_us/req=6.55 sys_us/req=1.20 reads/req=0.063 writes/req=0.065
members_r=100000 respstore zadd  no       P16 rps=   85616 user_us/req=9.28 sys_us/req=1.57 reads/req=0.000 writes/req=0.062
members_r=100000 redis     zadd  no       P16 rps=  235018 user_us/req=3.55 sys_us/req=0.57 reads/req=0.063 writes/req=0.065
members_r=100000 respstore zadd  no       P16 rps=   85727 user_us/req=8.85 sys_us/req=1.75 reads/req=0.000 writes/req=0.062
members_r=100000 redis     zadd  no       P16 rps=  299625 user_us/req=2.88 sys_us/req=0.42 reads/req=0.063 writes/req=0.065
```

Memory: resident set growth of the server process over one run of 200,000 ZADDs with `-r 100000` (two runs each):

```
respstore members=86486 rss_growth_kb=21896 bytes_per_member=259
redis     members=86500 rss_growth_kb=11520 bytes_per_member=136
respstore members=86629 rss_growth_kb=21944 bytes_per_member=259
redis     members=86599 rss_growth_kb=11904 bytes_per_member=140
```

Callgrind with `--cache-sim=yes` (build before F22, 200,000 ZADDs, pipeline 16, `-r 100000`; the simulated last-level cache is the host's 12 MB L3):

| | instructions | L1 data read misses | last-level data read misses |
|---|---:|---:|---:|
| respstore, inside `Server::event_loop` | 1,943,550,890 | 13,792,003 | 693,389 |
| respstore, whole run | 1,999,852,184 | 14,449,470 | 1,094,518 |
| Redis, whole run | 2,567,665,557 | 11,954,504 | 66,016 |

The whole-run respstore figure includes freeing the sorted set at shutdown; Redis does not free its dataset on exit.

