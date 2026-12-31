# Measurements

## Method

| | |
|---|---|
| Client host | 40 hardware threads, two sockets, fixed clock, nothing else running. In the tables "40" means that the client may use all of them, "8" that it is bound to 8. The two are different hosts with the same processors |
| Members | 3, each on a host of its own, version 5.7 (Enterprise for "40") |
| Clients | C++ of master (411e9b7da), C++ with this design, Java client 5.7.1 Enterprise ("40") and 5.7.0 ("8") on OpenJDK 21 |
| Build | Release, GCC 13, Boost 1.83, allocator of glibc, Linux 6.8 |
| Data | 100,000 keys, values of 512 bytes if the table says nothing else |
| Rounds | 5 rounds of 6 seconds for each load and client, after a warm-up of 3 seconds (Java 5). 10 rounds for `get_map()` and the values of a replicated map. The order of the clients changes in each round. Figures are medians |
| Processor time | User and system time of the whole client process, divided by its calls |
| Spread | How far the rounds of a client differ. A smaller difference between two clients is no result |

**The two machines are comparable.** They differ in their members and in the version of the Java client, see
the table. As a check, the second machine also ran all loads with its 40 hardware threads. Medians over all
loads, against Java:

| Machine | Calls per second | Processor time per call |
|---|---|---|
| first, 40 hardware threads | +6.6% | -22.1% |
| second, 40 hardware threads | +7.3% | -23.2% |
| second, bound to 8 | +10.3% | -11.8% |

So the difference between the "40" and "8" columns comes mostly from the number of hardware threads. Loads
with 128 callers scatter on the second machine with 40, so do not compare single ones.

### Hardware threads and cores

Each of the two machines has 2 processors with 10 cores each, and each core has 2 hardware threads
(Hyper-Threading): 2 x 10 x 2 = 40. The two hardware threads of a core share its execution units, so
together they are slower than two cores. 40 hardware threads are therefore not 40 cores.

"Bound to 8" is `taskset -c 0-7`: 8 hardware threads on 8 different cores of one processor. No two of them
share a core.

```mermaid
flowchart TB
    subgraph ours["Our test, bound to 8: 8 cores, one busy CPU in each"]
        direction LR
        a0["core 1<br/>CPU 0: client<br/>CPU 20: free"]:::own
        a1["core 2<br/>CPU 1: client<br/>CPU 21: free"]:::own
        a2["core 3<br/>CPU 2: client<br/>CPU 22: free"]:::own
        a3["core 4<br/>CPU 3: client<br/>CPU 23: free"]:::own
        a4["core 5<br/>CPU 4: client<br/>CPU 24: free"]:::own
        a5["core 6<br/>CPU 5: client<br/>CPU 25: free"]:::own
        a6["core 7<br/>CPU 6: client<br/>CPU 26: free"]:::own
        a7["core 8<br/>CPU 7: client<br/>CPU 27: free"]:::own
        a0 ~~~ a1 ~~~ a2 ~~~ a3
        a4 ~~~ a5 ~~~ a6 ~~~ a7
    end
    subgraph cloud["Many cloud machines with 8 CPUs: 4 cores, two busy CPUs in each"]
        direction LR
        b0["core 1<br/>CPU 0: client<br/>CPU 1: client"]:::both
        b1["core 2<br/>CPU 2: client<br/>CPU 3: client"]:::both
        b2["core 3<br/>CPU 4: client<br/>CPU 5: client"]:::both
        b3["core 4<br/>CPU 6: client<br/>CPU 7: client"]:::both
        b0 ~~~ b1 ~~~ b2 ~~~ b3
    end
    ours ~~~ cloud
    classDef own fill:#96f2d7,stroke:#099268,color:#1f2328
    classDef both fill:#ffd8a8,stroke:#e8590c,color:#1f2328
```

*Are 8 hardware threads always the same? No. "CPU" is the Linux name for a hardware thread. Green: the client
has the whole core for one CPU. Orange: two CPUs with work share one core. Both have 8 hardware threads, but
the lower one has half the cores. We have not measured it, so do not read the "8" columns as its result.*

The [terms](README.md#appendix-terms) say how the client counts the hardware threads it may use.

### How to read the figures

**What to read carefully.** The final tables compare the finished design. The gains of single changes in
the topic documents are older: they compare a state with and without one change, mostly with each
program run twice in a round, and they do not add up. Some come from a host with 24 hardware threads
and two members, whose [clock follows the load](README.md#appendix-terms); the text says so. Profiles and hardware counters ran
apart from the measurements, because they cost processor time themselves.

**Java's warm-up of 5 seconds is short for its processor time.** With 120 seconds its calls per second
stay the same with 32 callers (within 2%), and its time per call falls by up to 4% (6 loads, 4 rounds on
each of two hosts). The lead in processor time is then 1 to 4 points smaller in these loads.

## Final figures

"Java" is calls per second and µs of processor time for each call. The other columns are changes, first
of the calls, then of the time. The number after the load is the number of callers.

| Load | 40: Java | against master | against Java | 8: Java | against master | against Java |
|---|---|---|---|---|---|---|
| get, 1 | 2.8K, 69.5 | +46%, -68% | +7%, -23% | 2.8K, 69.2 | +32%, -51% | +1%, -8% |
| get, 32 | 304K, 21.6 | +53%, -72% | +4%, -22% | 283K, 16.2 | +112%, -68% | +14%, -10% |
| get, 128 | 657K, 18 | +223%, -74% | +22%, -14% | 522K, 12.3 | +256%, -72% | +16%, -6% |
| put, 1 | 1.7K, 115.7 | +41%, -60% | +8%, -15% | 1.7K, 101.3 | +36%, -54% | +13%, -13% |
| put, 32 | 193K, 30 | +37%, -68% | +5%, -25% | 187K, 21.3 | +56%, -63% | +6%, -8% |
| put, 128 | 443K, 22.5 | +194%, -71% | +12%, -13% | 421K, 14.1 | +197%, -71% | +6%, -4% |
| get of 1 KB, 32 | 290K, 22.6 | +61%, -75% | +7%, -26% | 269K, 17 | +129%, -71% | +16%, -12% |
| get of 10 KB, 32 | 182K, 39.9 | +74%, -82% | +9%, -29% | 127K, 28.9 | +190%, -81% | +39%, -22% |
| put of 10 KB, 32 | 102K, 55.8 | +49%, -82% | +8%, -32% | 83K, 39.8 | +122%, -81% | +16%, -24% |
| get, 8 callers, 64 in flight each | 760K, 18 | +430%, -89% | +77%, -64% | 844K, 7.4 | +656%, -89% | +68%, -43% |
| put, 8 callers, 64 in flight each | 617K, 19.8 | +351%, -87% | +26%, -56% | 580K, 10.2 | +384%, -85% | +34%, -36% |
| get, 32, at 25,000 per second | 25K, 58.6 | time -51% | time -33% | 25K, 38.7 | time -55% | time -35% |
| put, 32, at 25,000 per second | 25K, 69.9 | time -49% | time -31% | 25K, 49.5 | time -55% | time -37% |
| get_all of 10 keys, 32 | 118K, 89.7 | +389%, -89% | -1%, -19% | 100K, 55.4 | +615%, -89% | +17%, -15% |
| put_all of 10 entries, 32 | 64K, 182 | +275%, -83% | +16%, -47% | 57K, 99.7 | +309%, -83% | +22%, -34% |
| get with then(), 32 | 258K, 46 | +688%, -92% | +22%, -58% | 204K, 27.8 | +598%, -88% | +52%, -41% |
| pipelining, 200 gets, 1 | 1.4K, 4861.2 | +399%, -89% | +4%, -63% | 1.3K, 3094.2 | +281%, -87% | +11%, -55% |
| map values, 32 | 111K, 42 | +28%, -77% | +1%, -28% | 102K, 31.2 | +61%, -79% | +10%, -33% |
| list get, 32 | 295K, 14.8 | +51%, -72% | +1%, -1% | 296K, 13.6 | +96%, -69% | +8%, -14% |
| queue offer or poll, 32 | 214K, 24.7 | +39%, -69% | +6%, -17% | 211K, 18.5 | +67%, -64% | +9%, -4% |
| replicated map get, 32 | 292K, 22.9 | +58%, -75% | +7%, -28% | 285K, 15.9 | +119%, -69% | +11%, -7% |
| executor, key owner, 32 | 244K, 35.6 | +40%, -68% | +12%, -46% | 205K, 26.7 | +73%, -61% | +31%, -36% |
| near cache hit, 32 | 46.9M, 0.7 | 55 times, -98% | +29%, -29% | 13.9M, 0.6 | 13 times, -92% | +53%, -33% |
| near cache miss, 32 | 200K, 37.4 | 81 times, -95% | +27%, -27% | 230K, 24.8 | 77 times, -96% | +16%, -22% |
| near cache, 10% writes, 32 | 1.1M, 7.3 | +90%, -80% | 0%, -18% | 1.0M, 5.2 | +149%, -71% | +8%, -8% |

All 106 loads together. For six there is no comparison of calls with Java: three run at a set rate, three
exist only in the C++ program. One load is compared with two forms of the Java program.

| | 40 | 8 |
|---|---|---|
| Calls against Java, median | +7%, ahead in 89 of 101 | +10%, ahead in 95 of 101 |
| Time against Java, median | -22%, less in 101 of 104 | -12%, less in 100 of 104 |
| Calls against master, median | 1.9 times | 2.3 times |
| Time against master, median | -72% | -70% |
| Behind master by more than the spread | none | none |

Master gave no result for one load on "40", a near cached `get_all` with half of its keys cached. The
largest loss against master inside the spread is reading the values of a replicated map: -10%, spread 16%.

CP, SQL and others, 32 callers, 40 hardware threads, 5 rounds, measured later with the same method:

| Load | Master against Java | This design against Java |
|---|---|---|
| SQL: `SELECT` by key | -56%, +396% | +3%, -17% |
| SQL: 200 rows in pages | -39%, +187% | +3%, -16% |
| SQL: `UPDATE` by key | -7%, +81% | +3%, -27% |
| Atomic long, get | -8%, +66% | -2%, -48% |
| Fenced lock, lock and unlock | -26%, +86% | +1%, -44% |
| Semaphore, acquire and release | -26%, +297% | -1%, -25% |
| Latch, count down | -7%, +106% | 0%, -30% |
| Transaction with a queue | fails, see #1506 | +21%, -29% |
| Transaction with a map | fails, see #1506 | +4%, -26% |
| Continuation that nobody waits for, `launch::sync` | not in this run | +9%, -33% |
| The same without a policy | not in this run | +8%, -29% |

The last two rows have 4 callers with 64 `get` calls in flight each, and 8 rounds.

## Behind Java

Loads whose median is behind, in calls or in processor time. ❗ marks those that are behind by more than
the spread.

| Load, callers | Cores | Calls | Time | Spread of the calls |
|---|---|---|---|---|
| ❗ **`get_map()` of a map that exists, 32** | 40 | -66% | 3 times | 5% |
| ❗ the same | 8 | -68% | 2 times | 3% |
| ❗ **Topic publish, 128** | 40 | -20% | +8% | 14% |
| ❗ **`execute_on_keys()`, 32** | 8 | -1.9% | -39% | 1.4% |
| the same | 40 | -1.6% | -39% | 5% |
| Ringbuffer add, 128 | 40 | -7% | +3% | 35% |
| Set contains, 128 | 40 | -3% | -3% | 22% |
| PN counter add, 32 | 40, 8 | -2% | -22%, -25% | 14%, 4% |
| Replicated map with near cache, 10% writes, 32 | 8 | -1% | -5% | 4% |
| Map size, 32 | 8 | -1% | -27% | 3% |
| Map entries, 128; ringbuffer add_all, 32; get_all of 10 keys, 32 | 40 | -1% | -19% to -38% | 5% to 30% |
| List set, 32 | 8 | -1% | -1% | 18% |
| Map clear, 32; replicated map put_all, 32 | 40 | 0% | -28%, -15% | 2% to 7% |
| ❗ **Map remove, 128** | 8 | +7% | +2.6% | 3% |
| `put_if_absent()`, 128 | 8 | +4% | +1% | 3% |
| PN counter get, 32 (later series, 6 rounds) | 40 | -12% and -16% | -22% | two runs of one build |
| Flake id, 32 | 40 | +13% | 5.5 times | not computed |
| CP: try_lock, atomic get, set and increment, semaphore, 32 | 40 | -1% to -3% | -25% to -48% | not computed |

**Why `topic.publish` with 128 callers is no loss.** A topic lives in one partition, so one member serves
all callers, with three busy threads. Its host has two sockets. When Linux keeps the three on one socket,
a run reaches 590,000 calls per second, else about 460,000, with either client. In the final run C++ met
the slow case in 3 of 5 rounds and Java in 1. With the member's threads held in place (6 rounds):

| Threads of the member | This design | Java |
|---|---|---|
| on one socket | 592,000 (579,000 to 600,000) | 590,000 (582,000 to 597,000) |
| forced onto both | 421,000 to 558,000 | 451,000 to 548,000 |
| where Linux puts them | 363,000 to 598,000 | 464,000 to 594,000 |

Other structures in a single partition behave the same way. This design against Java, 8 rounds, members where
Linux puts them and held on one socket:

| Load, callers | Calls, free | Calls, held |
|---|---|---|
| Ringbuffer add, 128 | 0% | +2% |
| Set contains, 128 | -3% | 0% |
| List set, 32 | -3% | 0% |
| PN counter get, 32 (no single partition) | -11% | -8% |

**An older host,** 24 hardware threads on 2 sockets, clock that follows the load, two members, 10 rounds:

| Load, callers | Calls | Processor time |
|---|---|---|
| **get, 128** | -6% | +11% |
| **put, 128** | -5% | +10% |
| get, 32 | +9% | -22% |
| put, 32 | +3% | -23% |

The extra processor time with 128 callers is a slower clock and not more work. The host sets its clock by how
busy it is, and C++ keeps it less busy. We held the clock high for both programs (8 rounds, `uclampset`):

| 128 callers | Clock as the host sets it: C++, Java | Time, as it is | Time, equal clock | Calls, equal clock |
|---|---|---|---|---|
| get | 1.91, 2.34 GHz | +7% | **-18%** | -3% |
| put | 1.70, 2.17 GHz | +8% | **-5%** | -2% (inside the spread) |

A second series gave -18% and -2% for the time, -3% and -4% for the calls. No setting of the client closes the
rest. With 512 callers C++ makes 48% more calls than Java on this host.

One load is left out: `get` with one caller and 32 calls in flight, 40 hardware threads. Its median in the
final run is 20% behind (spread 31%), because 3 of 5 rounds were slow. In 25 later rounds no slow one came
back, and the medians were 8 and 11% ahead. We do not know what disturbed the three rounds.

The figures are from before two late changes: the PN counter reads without a lock, and the reading
thread tries again to deliver. The later series of the PN counter is in the table.

**Values of 10 KB with many callers** were measured later, against Java with a heap of 5 GB, on two hosts
with 40 hardware threads (12 rounds). With the 2 GB of the final run Java loses up to 9% of its calls in
a `put` with 160 callers, and nothing that we can measure with 32.

| Load, 10 KB | Calls, host 1 and 2 | Processor time |
|---|---|---|
| **set, 80 callers** | **-5% and -4%** | -28% and -28% |
| put, 80 callers | +18% (spread 17%) and +2% | -26% and -24% |
| put, 160 callers | -2% and +8% | -24% and -25% |

`put` with 160 callers changes from series to series: in another one it was 6% behind on host 2. In a
comparison of 15 minutes for each test both clients were equally fast in the mean of 5 rounds. A write thread for each
connection makes `set` as fast as in Java, but [costs too much](writing-requests.md#key-decisions).

**Not covered:** ARM, Windows, macOS and virtual machines; more than 8 members; TLS with this final state
([tls.md](tls.md) has older figures).

## How to repeat it

The method above is the recipe. Our two benchmark programs are not in this repository. Points that
we learned the hard way:

- Include a fixed rate far below the limit. It shows costs that a full load hides.
- For a pull request compare it with its base, and run the base twice in each round.
- Two builds can differ by about 4% in processor time only because their code lies at other addresses:
  two functions that nobody calls made `set` 3.8% dearer. For a smaller difference count instructions.
  This also holds for the older differences below 4% between two builds in these documents.
- A load at the limit of a rule needs more rounds. `get` with 8 callers and 64 in flight showed a loss
  of 5.7% after 5 rounds, 3.2% after 10, and none in a new run of 20.
