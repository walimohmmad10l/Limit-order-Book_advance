# Low-Latency C++20 Limit Order Book & Matching Engine

A deterministic, multi-architecture **Limit Order Book (LOB) & Matching Engine** built in **C++20** with a **Lock-Free SPSC I/O pipeline**, **zero-copy NASDAQ ITCH 5.0 & Indian NSE MTBT binary protocol codecs**, a **64-byte binary write-ahead recovery journal**, a **3-way differential fuzzer**, and a **native CPython C++ extension** for quantitative market-making research.

---

## Exchange Protocols & Market Semantics

This repository implements zero-copy L3 order-by-order binary codecs and feed adapters for **two major global equity exchange protocols**, translating both into fixed-point integer ticks with zero heap allocations on the decode path:

| Exchange / Protocol | Header | Wire Endianness | Price Representation | Supported Messages & Features |
| :--- | :--- | :--- | :--- | :--- |
| **NASDAQ TotalView-ITCH 5.0** | `include/lob/itch5.hpp` | Big-Endian (Network Order) | 4-decimal fixed-point (`$0.0001` ticks) | `'A'` Add, `'F'` Add MPID, `'E'` Order Executed, `'X'` Partial Cancel, `'D'` Delete, `'U'` Replace; 2B length-framed stream decoder |
| **NSE India MTBT (Multicast Tick-by-Tick)** | `include/lob/nse_tbt.hpp` | Little-Endian (x86 Native) | Integer **paise** (`₹0.05` equity tick scaling) | `STREAM_HEADER` (`msg_len`, `stream_id`, `seq_no`), `'N'` New, `'M'` Modify, `'X'` Cancel, `'T'` Trade; per-stream `SeqGapTracker` & security `token` filtering |

> **Data Scope Note:** Live NSE MTBT / BSE EOBI UDP multicast feeds require exchange colocation. Included tests and CLI demos (`--demo`, `--nse-demo`) encode/decode valid binary ITCH 5.0 and NSE MTBT wire streams deterministically offline, while `parse_framed_stream` and `parse_mtbt_stream` can also replay external raw binary captures.

---

## Architecture Evolution: V1 → V2 → V3

All three matching engines implement the compile-time `OrderBookEngine` C++20 `concept` (zero `virtual` dispatch overhead) and are cross-checked trade-for-trade and L3-FIFO-hash-for-hash:

| Engine | Price Ladder | Order Queue | Order ID Index | Trade-off |
| :--- | :--- | :--- | :--- | :--- |
| **V1 (`V1StlOrderBook`)** | `std::map` (Red-Black tree) | `std::list` | `std::unordered_map` | Readable verification oracle; per-order heap allocations & tree pointer chasing |
| **V2 (`V2FlatOrderBook`)** | Direct flat `std::vector<PriceLevel>` | Intrusive 32-bit DLL in `OrderPool` | Open-addressed `FlatOrderIdMap` (backward-shift deletion) | Zero hot-path allocations; suffers linear scan spikes on sparse price gaps |
| **V3 (`V3BitmapOrderBook`)** | Flat `PriceLevel` array + 3-level `PriceBitmap` (`std::countr_zero` / `std::countl_zero`) | Intrusive 32-bit DLL in `OrderPool` | Open-addressed `FlatOrderIdMap` | Zero hot-path allocations + $O(1)$ bit-scan jumps over arbitrary price gaps |

---

## Exchange Semantics & Systems Features

* **Fixed-Point Ticks (`int64_t`):** Zero floating-point arithmetic.
* **Order Types:** `Limit` (GTC), `Market`, `IOC` (Immediate-or-Cancel), `FOK` (Fill-or-Kill with atomic pre-scan), and `PostOnly` (maker-only rejection if crossing).
* **Self-Trade Prevention (STP):** `CancelNewest`, `CancelOldest`, and `DecrementAndCancel` keyed on `trader_id` (including FOK + STP interaction).
* **Iceberg Orders:** Splits `visible_qty` (published on L2 depth) and `hidden_qty` (reserve); replenishes and moves to the back of the price-level FIFO queue on tip exhaustion.
* **Modify Rules:** Same-price quantity reduction preserves FIFO time priority; quantity increase or repricing cancels and re-submits to the back of the queue (crossing if aggressive).
* **Lock-Free SPSC Pipeline:** Cache-line-isolated (`alignas(64)`) `SpscRingBuffer<EngineCommand>` with `acquire`/`release` ordering and local `head_cache_`/`tail_cache_` shadows to eliminate MESI cache-line ping-pong.
* **NASDAQ ITCH 5.0 Codec (`itch5.hpp`):** Zero-copy big-endian parser/encoder for `'A'`, `'F'`, `'E'`, `'X'`, `'D'`, and `'U'` messages.
* **Indian NSE MTBT Codec (`nse_tbt.hpp`):** Zero-copy little-endian parser/encoder for NSE Multicast Tick-by-Tick (`STREAM_HEADER`, `'N'`, `'M'`, `'X'`, `'T'`) in integer **paise** (e.g., 5-paise `₹0.05` equity ticks) with per-stream `SeqGapTracker` UDP gap/duplicate detection and token filtering.
* **Binary Write-Ahead Journal (`journal.hpp`):** 64-byte (`sizeof(EngineCommand) == 64`) binary command log for deterministic crash-recovery replay.

---

## Measured Results (Windows x86-64, GCC 16.1.0 `-std=c++20 -O3 -march=native`)

### 1. Engine Benchmarks (`lob_benchmark.exe --ops=200000`, TSC `2.496 GHz`)

| Engine | Workload | Throughput (Mops/s) | p50 (ns) | p99 (ns) | p99.9 (ns) | p99.99 (ns) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| `V1_STL` | `tight-200` | 8.69 | 93.75 | 354.17 | 556.09 | 8,959.94 |
| `V2_Flat` | `tight-200` | 7.35 | 111.78 | 280.85 | 415.06 | 8,696.32 |
| `V3_Bitmap` | `tight-200` | 7.31 | 112.18 | **270.03** | **377.40** | 12,357.38 |
| `V1_STL` | `sparse-150k` | 6.63 | 109.38 | 500.00 | 877.80 | 22,036.87 |
| `V2_Flat` | `sparse-150k` | 0.23 | 145.83 | 65,971.58 | 135,246.04 | 258,252.09 |
| **`V3_Bitmap`** | `sparse-150k` | **6.49** | 114.18 | **333.73** | **543.67** | **9,309.70** |

* **Key Finding:** On sparse books (`sparse-150k`), `V2_Flat` collapses (`65.97 µs` at `p99`) due to linear tick scanning across empty levels. `V3_Bitmap` uses 3-level hardware bit-scanning to cut `p99` latency by **~197×** (`333.73 ns`) while maintaining **100% identical `StateHash`** across all three engines.

### 2. 3-Way Differential Fuzzing (`fuzz_diff.exe --ops=250000`)

All three engines (`V1 == V2 == V3`) are fuzz-tested side-by-side across randomized `Limit`, `Market`, `IOC`, `FOK`, `PostOnly`, `Iceberg`, `Cancel`, `Modify`, and all 3 `STP` modes, asserting exact `OrderAck`, `Trade` sequence, `TopOfBook`, and full L3 FIFO `state_hash()` parity:
* `tight-200`: 250,000 ops, 137,623 trades — **100% parity**
* `sparse-190k`: 125,000 ops, 68,704 trades — **100% parity**

### 3. Quant Trader Market-Making Simulation (`python/market_maker_sim.py`, 12,000 steps)

Native CPython C++20 extension (`lob_py.pyd`) wrapping `V3BitmapOrderBook` over an Ornstein-Uhlenbeck mean-reverting + informed-flow L3 simulation:

| Strategy | Fills | End Inv | Max \|Inv\| | Final PnL | Max Drawdown | Sharpe |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `Naive Symmetric MM` | 445 | -89 | 127 | 4,390.00 | 881.00 | 1.77 |
| **`Skewed-OBI MM`** | 420 | **-10** | **39** | 3,864.00 | **92.50** | **6.96** |

> *(`Max |Inv|` and `Max Drawdown` reflect risk reduction via Order-Book-Imbalance microprice + Avellaneda-Stoikov-style inventory skew quoting with `PostOnly` orders.)*

---

## Build & Run

### Windows (PowerShell + MSYS2 `g++`)

```powershell
# Compile all tests, benchmarks, CLI, and Python extension + run full test suite
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Config Release

# 1. Watch a guided step-by-step market walkthrough + ITCH/NSE MTBT/SPSC demo
.\build\lob_cli.exe --demo
.\build\lob_cli.exe --nse-demo

# 2. Interactive order book REPL (submit buy/sell/cancel/modify and inspect L2 depth)
.\build\lob_cli.exe

# 3. Run V1 vs V2 vs V3 latency & throughput benchmark (writes build/benchmark_results.csv)
.\build\lob_benchmark.exe --ops=200000

# 4. Run 3-way differential fuzzer (V1 == V2 == V3)
.\build\fuzz_diff.exe --ops=250000

# 5. Run Python Market-Making & Order-Book Imbalance simulation on C++ V3 engine
C:\msys64\ucrt64\bin\python.exe python\market_maker_sim.py
```

### Linux / CMake (+ `perf` Hardware Counter Profiling)

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
perf stat -e cycles,instructions,L1-dcache-load-misses,LLC-load-misses,branch-misses ./build/lob_benchmark --ops=500000
```

---

## Repository Layout

```text
include/lob/
  types.hpp              # Fixed-point domain types, OrderRequest/Trade/Ack, FNV-1a state hashing
  order_book_concept.hpp # Compile-time OrderBookEngine C++20 concept (zero virtual dispatch)
  v1_stl_book.hpp        # V1 STL verification oracle (std::map + std::list + std::unordered_map)
  order_pool.hpp         # Pre-allocated OrderPool arena + 32-bit intrusive FIFO doubly-linked lists
  flat_order_id_map.hpp  # Open-addressed flat hash table with backward-shift deletion
  v2_flat_book.hpp       # V2 zero-allocation flat price-ladder matching engine
  price_bitmap.hpp       # 3-level 64-bit hierarchical occupancy bitmap (<bit> intrinsics)
  v3_bitmap_book.hpp     # V3 bitmap-accelerated sparse/tight matching engine
  spsc_ring_buffer.hpp   # Lock-free cache-line-isolated SPSC ring buffer
  itch5.hpp              # Zero-copy big-endian NASDAQ ITCH 5.0 parser, encoder & adapter
  nse_tbt.hpp            # Zero-copy little-endian NSE MTBT codec (paise ticks, seq-gap tracker)
  journal.hpp            # 64-byte EngineCommand envelope & binary write-ahead recovery journal
  thread_pipeline.hpp    # Pinned 2-thread SPSC pipeline & calibrated __rdtsc() helpers
src/
  lob_cli.cpp            # Guided --demo walkthrough & interactive L2/L3 terminal REPL
benchmarks/
  lob_benchmark.cpp      # V1 vs V2 vs V3 latency/throughput & coordinated-omission SPSC benchmark
python/
  lob_py.cpp             # Native CPython C++20 extension wrapping V3BitmapOrderBook
  market_maker_sim.py    # Naive vs Skewed-OBI PostOnly market-making backtester
tests/
  test_v1_oracle.cpp     # Core exchange semantics & edge-case unit tests
  test_v2_and_map.cpp    # V2 flat engine, OrderPool & backward-shift map tests
  test_v3_and_bitmap.cpp # 3-level PriceBitmap boundary & sparse jump tests
  test_phase4_pipeline.cpp # SPSC 1M stress, ITCH 5.0 replay & journal recovery tests
  test_nse_tbt.cpp       # NSE MTBT little-endian, seq-gap detection & SPSC replay tests
  fuzz_diff.cpp          # 3-way differential fuzzer (V1 == V2 == V3)
```

