import os
os.add_dll_directory(r"C:\Users\saite\AppData\Local\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin")

import gc
import statistics
import time
import pandas as pd
import fastparser  # type: ignore

FILE = "trades.csv"
RUNS = 7

def fast_read_csv(filepath):
    raw = fastparser.read_csv(filepath)
    cols = {
        k: pd.Categorical.from_codes(v[1], categories=v[2])
        if isinstance(v, tuple) and v[0] == "__cat__"
        else v
        for k, v in raw.items()
    }
    return pd.DataFrame(cols, copy=False)

# Warmup
df_pd = pd.read_csv(FILE)
df_cpp = fast_read_csv(FILE)

# Verify correctness
assert df_pd.shape == df_cpp.shape, f"Shape mismatch: {df_pd.shape} vs {df_cpp.shape}"
pd_rev = (df_pd["price"] * df_pd["quantity"]).sum()
cpp_rev = (df_cpp["price"] * df_cpp["quantity"]).sum()
assert abs(pd_rev - cpp_rev) < 1e-2, f"Revenue mismatch: {pd_rev} vs {cpp_rev}"

def bench(fn):
    times = []
    for _ in range(RUNS):
        gc.collect()
        t0 = time.perf_counter()
        res = fn()
        t1 = time.perf_counter()
        times.append(t1 - t0)
        del res
    return min(times), statistics.median(times)

pd_min, pd_med = bench(lambda: pd.read_csv(FILE))
cpp_min, cpp_med = bench(lambda: fast_read_csv(FILE))

print(f"Rows parsed   : {len(df_cpp):,}")
print(f"Total Revenue : ${cpp_rev:,.2f}")
print(f"Pandas        : min {pd_min:.4f}s | median {pd_med:.4f}s")
print(f"fastparser    : min {cpp_min:.4f}s | median {cpp_med:.4f}s")
print(f"Speedup       : min {pd_min / cpp_min:.2f}x | median {pd_med / cpp_med:.2f}x")