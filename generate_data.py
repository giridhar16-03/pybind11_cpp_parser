import random

symbols = ["AAPL", "GOOG", "MSFT", "AMZN", "NVDA"]

with open("trades.csv", "w") as f:
    f.write("id,symbol,price,quantity\n")
    for i in range(1, 500_001):
        sym = symbols[i%5]
        price = round(100.0 + (i%500) * 0.37, 2)
        qty = (i%100) + 1
        f.write(f"{i},{sym},{price},{qty}\n")
print("Generated trades.csv")