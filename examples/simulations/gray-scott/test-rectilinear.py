#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0
"""Regression checks for the gray-scott rectilinear grid option.

    python3 test-rectilinear.py <gray-scott-binary> [mpirun]

Needs numpy and the adios2 Python module. Runs small (L=32) cases with noise off:
  1. rectilinear with stretch=0 must reproduce the uniform code (4 ranks)
  2. a stretched grid must give identical results on 1 and 4 ranks
  3. checkpoint + restart must reproduce an uninterrupted run
  4. u+v (Du=Dv, F=k=0) must be conserved in volume-weighted sum on a stretched grid
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile

import numpy as np
from adios2 import Stream  # pylint: disable=import-error

HERE = os.path.dirname(os.path.abspath(__file__))
L = 32
BASE = {
    "L": L,
    "Du": 0.2,
    "Dv": 0.1,
    "F": 0.01,
    "k": 0.05,
    "dt": 0.5,
    "noise": 0.0,
    "steps": 300,
    "plotgap": 300,
    "output": "gs.bp",
    "checkpoint": False,
    "checkpoint_freq": 1000,
    "checkpoint_output": "ckpt.bp",
    "restart": False,
    "restart_input": "ckpt.bp",
    "adios_config": os.path.join(HERE, "adios2.xml"),
    "adios_span": False,
    "adios_memory_selection": False,
    "mesh_type": "image",
    "grid_type": "rectilinear",
    "domain_size": float(L),
    "stretch": 0.5,
    "seed_half_width": 0.0,
}


def run(binary, mpirun, workdir, name, nprocs, **kw):
    d = os.path.join(workdir, name)
    os.makedirs(d, exist_ok=True)
    settings = dict(BASE, **kw)
    with open(os.path.join(d, "s.json"), "w", encoding="utf-8") as f:
        json.dump(settings, f)
    cmd = [mpirun, "-n", str(nprocs), binary, "s.json"]
    res = subprocess.run(cmd, cwd=d, capture_output=True, text=True, check=False)
    if res.returncode != 0:
        sys.exit(f"{name}: run failed\n{res.stdout}\n{res.stderr}")
    return d


def read_steps(d, var):
    out = []
    with Stream(os.path.join(d, "gs.bp"), "r") as s:
        for st in s.steps():
            out.append(np.asarray(st.read(var)))
    return out


def check(label, value, tol):
    ok = value <= tol
    print(f"{'PASS' if ok else 'FAIL'}  {label}: {value:.3e} (tol {tol:.0e})")
    return ok


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    binary = os.path.abspath(sys.argv[1])
    mpirun = sys.argv[2] if len(sys.argv) > 2 else "mpirun"
    work = tempfile.mkdtemp(prefix="gs-rect-test-")
    ok = True
    try:
        uni = run(binary, mpirun, work, "uni", 4, grid_type="uniform", domain_size=0.0)
        rect0 = run(binary, mpirun, work, "rect0", 4, stretch=0.0)
        for v in "UV":
            diff = abs(read_steps(uni, v)[-1] - read_steps(rect0, v)[-1]).max()
            ok &= check(f"stretch=0 vs uniform, {v}", diff, 1e-12)

        r1 = run(binary, mpirun, work, "r1", 1)
        r4 = run(binary, mpirun, work, "r4", 4)
        diff = abs(read_steps(r1, "U")[-1] - read_steps(r4, "U")[-1]).max()
        ok &= check("stretched, 1 rank vs 4 ranks, U", diff, 1e-12)

        full = run(binary, mpirun, work, "full", 4, steps=600, plotgap=200)
        run(
            binary,
            mpirun,
            work,
            "rst",
            4,
            steps=400,
            plotgap=200,
            checkpoint=True,
            checkpoint_freq=400,
        )
        rst = run(binary, mpirun, work, "rst", 4, steps=600, plotgap=200, restart=True)
        diff = abs(read_steps(full, "U")[-1] - read_steps(rst, "U")[-1]).max()
        ok &= check("restart vs uninterrupted, U", diff, 1e-12)

        cons = run(binary, mpirun, work, "cons", 4, F=0.0, k=0.0, Du=0.1, Dv=0.1, plotgap=100)
        j = np.arange(L + 1) / L
        faces = L * (j + BASE["stretch"] * np.sin(2 * np.pi * j) / (2 * np.pi))
        w = np.diff(faces)
        vol = w[:, None, None] * w[None, :, None] * w[None, None, :]
        u, v = read_steps(cons, "U"), read_steps(cons, "V")
        mass = [((a + b) * vol).sum() for a, b in zip(u, v)]
        ok &= check("conservation of volume-weighted u+v", abs(mass[-1] - mass[0]) / mass[0], 1e-10)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print("ALL PASSED" if ok else "SOME CHECKS FAILED")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
