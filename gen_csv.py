#!/usr/bin/env python3
"""
Generate N synthetic CSV files of approximately TARGET_MB each.
Usage: python3 gen_csv.py [n_files] [target_mb] [outdir]
"""
import sys
import os
import random
import string

N_FILES   = int(sys.argv[1]) if len(sys.argv) > 1 else 8
TARGET_MB = int(sys.argv[2]) if len(sys.argv) > 2 else 200
OUTDIR    = sys.argv[3]      if len(sys.argv) > 3 else "."

TARGET_BYTES = TARGET_MB * 1024 * 1024
HEADER = "id,first_name,last_name,email,department,salary,hire_date,score\n"
# Approximate bytes per row: ~80
ROWS_PER_FILE = TARGET_BYTES // 80

DEPTS = ["Engineering","Marketing","Finance","HR","Sales","Legal","Operations","Research"]
NAMES_F = ["Alice","Beth","Carol","Diana","Eva","Fiona","Grace","Hannah"]
NAMES_L = ["Smith","Jones","Brown","Davis","Wilson","Moore","Taylor","Anderson"]

os.makedirs(OUTDIR, exist_ok=True)

for i in range(N_FILES):
    path = os.path.join(OUTDIR, f"synthetic_{i:02d}.csv")
    rng  = random.Random(i * 0xdeadbeef)
    print(f"Writing {path} (~{TARGET_MB}MB, {ROWS_PER_FILE:,} rows)...", flush=True)
    with open(path, "w", buffering=1 << 20) as f:
        f.write(HEADER)
        for row in range(ROWS_PER_FILE):
            fn   = rng.choice(NAMES_F)
            ln   = rng.choice(NAMES_L)
            dept = rng.choice(DEPTS)
            sal  = rng.randint(40000, 200000)
            yr   = rng.randint(2000, 2024)
            mo   = rng.randint(1, 12)
            dy   = rng.randint(1, 28)
            scr  = round(rng.random() * 100, 2)
            uid  = ''.join(rng.choices(string.ascii_lowercase, k=6))
            f.write(f"{row},{fn},{ln},{uid}@example.com,{dept},{sal},"
                    f"{yr}-{mo:02d}-{dy:02d},{scr}\n")

print("Done.")
