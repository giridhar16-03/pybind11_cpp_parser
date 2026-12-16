
# FastParser — High-Performance C++17 CSV Parser for Python

FastParser is a cross-platform, multithreaded C++17 CSV parser exposed to Python via **pybind11**. It memory-maps large CSV files directly into address space, parses columns in parallel outside the Python GIL, and hands zero-copy NumPy arrays and dictionary-encoded categoricals straight back to Python.

Benchmarked against `pandas.read_csv()` across both local Windows and Kaggle Linux environments, FastParser achieves **3.8x–6.2x speedups** on datasets ranging from 500K-row trade logs to 3,136-column numerical matrices.

---

## The Idea

Standard CSV loading in Python pays heavy overhead from row-by-row object allocation, repeated buffered I/O copies, and single-threaded tokenization. FastParser eliminates those bottlenecks by moving the entire ingestion pipeline into native C++17:

```text
CSV File on Disk
   │
   ▼  1. OS Memory Mapping (MapViewOfFile / mmap + MADV_SEQUENTIAL)
Raw Byte Buffer (No full-file read/copy loop)
   │
   ▼  2. Header Normalization + Sample Schema Inference (1,000 rows)
Inferred Column Types + Row Count Estimation (Pre-allocated Vectors)
   │
   ▼  3. Newline-Aligned Chunk Split + GIL Release (py::gil_scoped_release)
┌──────────────┬──────────────┬──────────────┬──────────────┐
│ Worker 0     │ Worker 1     │ Worker 2     │ Worker N     │  (Lock-free thread-local
│ string_view  │ string_view  │ string_view  │ string_view  │   buffers + inline parsers)
└──────────────┴──────────────┴──────────────┴──────────────┘
   │
   ▼  4. Type Reconciliation + Fast memcpy Merge & Category ID Remapping
   │
   ▼  5. Zero-Copy Handoff via py::capsule Ownership Transfer
Python dict { col_name: np.ndarray | ("__cat__", codes, categories) | list }
```

---

## How It Works (The Process)

* **Cross-Platform Memory Mapping (`MappedFile`):** Maps files directly into virtual memory using `CreateFileW` / `CreateFileMappingW` / `MapViewOfFile` on Windows and `open` / `fstat` / `mmap` (`MADV_SEQUENTIAL`) on Linux.
* **Header Parsing:** Strips UTF-8 BOM (`EF BB BF`) if present, trims surrounding whitespace, assigns `Unnamed: N` to empty headers, and deduplicates repeated column names with `.1`, `.2`, etc.
* **Zero-Allocation RFC 4180 Tokenization (`read_row`):** Scans the mapped buffer using `std::string_view` without copying fields. Handles custom delimiters, quoted strings, `\r\n` endings, empty lines, and missing trailing fields—allocating into a temporary scratch buffer only when unescaping `""` quotes.
* **Schema Inference & Dynamic Type Promotion:** Samples up to `1,000` rows by default to infer `BOOL`, `INT64`, `FLOAT64`, or `STRING` and estimates total rows (with a 5% margin) to pre-allocate column buffers. If later rows contain nulls (`NA`, `N/A`, `null`, `NULL`, `NaN`, `nan`, `None`, or empty) or incompatible values, columns automatically promote (`INT64 -> FLOAT64 -> STRING`, `BOOL -> STRING`).
* **Inline Fast Numeric Parsing:** Uses tight inline loops for integers (up to 18 digits) and decimals (up to 15 digits via a precomputed `POW10_INV` lookup table), falling back to C++17 `std::from_chars` for scientific notation or extreme precision.
* **Lock-Free Multithreading & Ordered Merging:** Releases the Python GIL (`py::gil_scoped_release`) and splits files `>= 256 KiB` along newline boundaries across `hardware_concurrency()` workers. Workers write to isolated thread-local column buffers; once joined, the main thread merges numeric/boolean buffers with `std::memcpy` and remaps local categorical dictionaries in chunk order to preserve exact row ordering.
* **Zero-Copy Python & Categorical Handoff:** Transfers heap-allocated `std::vector<T>` memory directly into `py::array_t<T>` NumPy views managed by a `py::capsule` destructor. String columns with `<= 4,096` distinct values are dictionary-encoded as `("__cat__", codes, categories)` for instant conversion via `pd.Categorical.from_codes()`.

---

## Benchmarks & Execution Results

FastParser was tested both locally on Windows (synthetic financial dataset) and on Kaggle's Linux runtime using real-world public datasets after warming the OS page cache.

| Dataset | Environment | Shape (Rows × Cols) | `pandas.read_csv()` | `FastParser` | Speedup |
| --- | --- | --- | --- | --- | --- |
| **Synthetic Trades** (`trades.csv`) | Local (Windows) | 500,000 × 4 | 0.1914s median (0.1839s min) | 0.0316s median (0.0296s min) | **6.06x** median (**6.21x** min) |
| **S&P 500 5-Year Stocks** (`all_stocks_5yr.csv`) | Kaggle (Linux x86_64) | 619,040 × 7 | 0.4221s | 0.1107s | **3.81x** |
| **DeepSAT SAT-4** (`X_test_sat4.csv`) | Kaggle (Linux x86_64) | 99,999 × 3,136 | 30.5351s | 6.9396s | **4.40x** |

*Correctness verification on `trades.csv` confirms exact shape equality and total revenue agreement (`$5,010,105,000.00`) within `$0.01` between pandas and FastParser. Actual timings vary by CPU core count, compiler flags, disk/cache state, and Python/pandas versions.*

---

## Repository Structure

| File | Description |
| --- | --- |
| `parser.cpp` | Full C++17 engine: `MappedFile`, tokenizer, inline parsers, multithreading, and pybind11 bindings |
| `setup.py` | Build script for compiling `parser.cpp` into the `fastparser` Python extension |
| `generate_data.py` | Generates the 500,000-row `trades.csv` benchmark dataset (`id`, `symbol`, `price`, `quantity`) |
| `benchmark.py` | Runs 7 timed iterations comparing `pandas.read_csv()` vs. `FastParser` and validates output accuracy |
| `trades.csv` | Sample 500,000-row dataset (regenerated via `generate_data.py`) |
| `fastparser.cp313-win_amd64.pyd` | Prebuilt Windows 64-bit extension for CPython 3.13 (rebuild for other Python versions/OS) |
| `*.ipynb` | Kaggle benchmark notebook compiling `parser.cpp` on Linux and testing S&P 500 & DeepSAT datasets |

---

## Step-by-Step Execution Guide (Start to Finish)

Follow the section matching your environment to clone, compile, and run FastParser from scratch.

### Option 1: Local Execution on Windows

**Prerequisites:** Python 3.9+ and a C++17 compiler (MSVC Build Tools or MinGW-w64).

```powershell
# 1. Clone the repository and enter the project folder
git clone https://github.com/giridhar16-03/pybind11_cpp_parser.git
cd <your-repo-name>

# 2. (Recommended) Create and activate a virtual environment
py -m venv venv
.\venv\Scripts\activate

# 3. Install build and benchmark dependencies
py -m pip install --upgrade pip setuptools wheel pybind11 numpy pandas

# 4. Compile the C++17 extension in-place
py setup.py build_ext --inplace

# 5. Generate the 500,000-row sample dataset
py generate_data.py

# 6. Run the benchmark and correctness verification
py benchmark.py
```

> **Note:** If `benchmark.py` contains a machine-specific `os.add_dll_directory(...)` path from development, remove it or update it to point to your local MinGW `bin` folder before running step 6.

### Option 2: Local Execution on Linux / macOS

**Prerequisites:** Python 3.9+ and `g++` (GCC 9+) or `clang++` with C++17 support.

```bash
# 1. Clone the repository and enter the project folder
git clone https://github.com/giridhar16-03/pybind11_cpp_parser.git
cd pybind11_cpp_parser

# 2. (Recommended) Create and activate a virtual environment
python3 -m venv venv
source venv/bin/activate

# 3. Install dependencies
pip install --upgrade pip setuptools wheel pybind11 numpy pandas

# 4. Build the native extension
# Method A (Portable across Linux & macOS):
python3 setup.py build_ext --inplace

# Method B (Direct g++ compilation on Linux with -O3 and native CPU tuning):
g++ -O3 -march=native -pthread -shared -std=c++17 -fPIC \
    $(python3 -m pybind11 --includes) \
    parser.cpp \
    -o fastparser$(python3 -c "import sysconfig; print(sysconfig.get_config_var('EXT_SUFFIX'))")

# 5. Generate the sample dataset and run the benchmark
python3 generate_data.py
python3 benchmark.py
```

### Option 3: Running on Kaggle (Cloud Linux Notebook)

You can compile and benchmark `parser.cpp` directly inside any Kaggle notebook against multi-million-cell datasets.

**Step 1 — Add `parser.cpp` to `/kaggle/working/`**

Either attach `parser.cpp` as a Kaggle Dataset/Model input and copy it over, or write it directly into a cell using `%%writefile /kaggle/working/parser.cpp`:

```bash
# If attached as an input model/dataset:
cp /kaggle/input/<your-path>/parser.cpp /kaggle/working/parser.cpp
```

**Step 2 — Install `pybind11` and compile the `.so` shared library**

```bash
!pip install -q pybind11

!g++ -O3 -march=native -pthread -shared -std=c++17 -fPIC \
    $(python3 -m pybind11 --includes) \
    /kaggle/working/parser.cpp \
    -o /kaggle/working/fastparser$(python3 -c "import sysconfig; print(sysconfig.get_config_var('EXT_SUFFIX'))")

!ls -lh /kaggle/working/fastparser*.so
```

*(Builds a ~342 KB native shared object such as `fastparser.cpython-313-x86_64-linux-gnu.so`)*

**Step 3 — Import `fastparser` and benchmark any Kaggle CSV**

```python
import sys, time, gc
import pandas as pd

sys.path.insert(0, "/kaggle/working")
import fastparser

FILE = "/kaggle/input/datasets/camnugent/sandp500/all_stocks_5yr.csv"  # Replace with any CSV path

def fast_read_csv(filepath, delimiter=",", sample_rows=1000, n_threads=0):
    raw = fastparser.read_csv(
        filepath,
        delimiter=delimiter,
        sample_rows=sample_rows,
        n_threads=n_threads,
    )
    cols = {
        k: pd.Categorical.from_codes(v[1], categories=v[2])
        if isinstance(v, tuple) and v[0] == "__cat__"
        else v
        for k, v in raw.items()
    }
    return pd.DataFrame(cols, copy=False)

# Warmup (loads file into Linux page cache)
_ = fast_read_csv(FILE)
gc.collect()

t0 = time.perf_counter()
df_pd = pd.read_csv(FILE)
t_pd = time.perf_counter() - t0
del df_pd; gc.collect()

t0 = time.perf_counter()
df_cpp = fast_read_csv(FILE)
t_cpp = time.perf_counter() - t0

print(f"Shape      : {df_cpp.shape}")
print(f"Pandas     : {t_pd:.4f}s")
print(f"fastparser : {t_cpp:.4f}s")
print(f"Speedup    : {t_pd / t_cpp:.2f}x")
```

---

## Python API Reference

```python
fastparser.read_csv(
    filepath,
    delimiter=",",
    sample_rows=1000,
    n_threads=0,
)
```

| Parameter | Type | Default | Description |
| --- | --- | --- | --- |
| `filepath` | `str` or `Path` | Required | Path to the input CSV file |
| `delimiter` | `str` (1 char) | `","` | Single-character field delimiter |
| `sample_rows` | `int` | `1000` | Initial rows inspected for schema inference and row estimation |
| `n_threads` | `int` | `0` | Worker thread count (`0` auto-detects via `std::thread::hardware_concurrency()`) |

### Output Type Mapping

| Detected Schema | C++ Storage | Returned Python Type |
| --- | --- | --- |
| Boolean | `std::vector<uint8_t>` | Zero-copy `np.ndarray` (`bool` view) |
| Integer | `std::vector<int64_t>` | Zero-copy `np.ndarray` (`int64`) |
| Float / Decimal | `std::vector<double>` | Zero-copy `np.ndarray` (`float64`, `NaN` for nulls) |
| Low-Cardinality Text (`<= 4,096` unique) | `std::vector<int32_t>` + dictionary | Tuple `("__cat__", np.ndarray[int32], list[str])` |
| High-Cardinality Text (`> 4,096` unique) | `std::vector<std::string>` | Standard Python `list[str]` |

---

## Current Limitations

* Always treats the first row as the header row.
* Supports single-character delimiters only.
* Does not implement specialized pandas options such as `parse_dates`, custom `na_values`, compressed `.gz`/`.zip` streaming, or chunked iteration.
* High-cardinality string columns (`> 4,096` unique values per worker) fall back to standard Python `list[str]` allocation.

---

## Troubleshooting

* **`ModuleNotFoundError: No module named 'fastparser'`:** Ensure you compiled the extension in the same directory you are running from (or add its folder to `sys.path`), and verify that the `.pyd`/`.so` suffix matches your active Python version.
* **`ImportError: DLL load failed` (Windows):** Rebuild with the same compiler runtime as your Python interpreter, or add your MinGW `bin` folder via `os.add_dll_directory(r"C:\path\to\mingw64\bin")` before `import fastparser`.
* **`pybind11` headers not found during build:** Run `pip install pybind11` inside the active Python environment and re-run the compile command.
* **Stale build after editing `parser.cpp`:** Recompile (`py setup.py build_ext --inplace` or re-run `g++`) before executing benchmarks.
