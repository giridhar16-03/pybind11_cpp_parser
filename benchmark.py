import os
os.add_dll_directory(r"C:\Users\saite\AppData\Local\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin")

import time
import fastparser  # type: ignore
def python_parser_trades(filepath) -> tuple[int, float]:
    rows = 0
    total_revenue = 0.0
    with open(filepath, "r") as f:
        next(f)
        for line in f:
            parts = line.split(",")
            price = float(parts[2])
            qty = int(parts[3])
            total_revenue += price * qty
            rows += 1
        return rows, total_revenue

t0 = time.perf_counter()
py_rows, py_rev = python_parser_trades("trades.csv")
py_time = time.perf_counter() - t0
t0 = time.perf_counter()
cpp_rows, cpp_rev = fastparser.parse_trades("trades.csv")
cpp_time = time.perf_counter() - t0
assert py_rows == cpp_rows, "Row count mismatch!"
print(f"Python: {py_rev} | C++: {cpp_rev} | Diff: {abs(py_rev - cpp_rev)}")
assert abs(py_rev - cpp_rev) < 1e-2, "Revenue mismatch!"
print(f"Rows parsed : {cpp_rows:,}")
print(f"Total Revenue : ${cpp_rev:,.2f}")
print(f"Python time : {py_time:,.4f}s")
print(f"CPP time : {cpp_time:,.4f}s")
print(f"Speed up : {py_time/cpp_time:,.2f}x")
