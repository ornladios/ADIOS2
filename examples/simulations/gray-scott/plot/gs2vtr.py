#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0
"""Convert gray-scott output on a rectilinear grid (gs.bp) to VTK RectilinearGrid files.

Writes one .vtr file per output step plus a .pvd time-series file that ParaView
opens directly (no Fides needed). Requires only numpy and the adios2 Python module.

    python3 gs2vtr.py gs.bp [outdir]

Handles both layouts written by the gray-scott example:
  * coords_{x,y,z} with L values   -> U, V stored as point data
  * coords_{x,y,z} with L+1 values -> U, V stored as cell data
"""

import argparse
import base64
import os
import sys

import numpy as np
from adios2 import Stream  # pylint: disable=import-error


def b64_array(a):
    """VTK XML inline binary: base64(uint32 byte count) followed by base64(raw data)."""
    raw = np.ascontiguousarray(a).tobytes()
    header = np.array([len(raw)], dtype="<u4").tobytes()
    return base64.b64encode(header).decode() + base64.b64encode(raw).decode()


def data_array(name, a, ncomp=1):
    vtk_type = {"float64": "Float64", "float32": "Float32", "int32": "Int32"}[str(a.dtype)]
    return (
        f'<DataArray type="{vtk_type}" Name="{name}" NumberOfComponents="{ncomp}" '
        f'format="binary">{b64_array(a)}</DataArray>'
    )


def write_vtr(path, x, y, z, fields, cell_data):
    npts = (len(x), len(y), len(z))
    extent = f"0 {npts[0] - 1} 0 {npts[1] - 1} 0 {npts[2] - 1}"
    arrays = "".join(data_array(name, np.asarray(f, dtype="<f8")) for name, f in fields.items())
    first = next(iter(fields))
    point = "" if cell_data else f'<PointData Scalars="{first}">{arrays}</PointData>'
    cell = f'<CellData Scalars="{first}">{arrays}</CellData>' if cell_data else ""
    coords = "".join(
        data_array(n, np.asarray(c, dtype="<f8")) for n, c in (("x", x), ("y", y), ("z", z))
    )
    with open(path, "w", encoding="utf-8") as f:
        f.write(
            '<?xml version="1.0"?>\n'
            '<VTKFile type="RectilinearGrid" version="1.0" byte_order="LittleEndian" '
            'header_type="UInt32">\n'
            f'<RectilinearGrid WholeExtent="{extent}"><Piece Extent="{extent}">'
            f"{point}{cell}<Coordinates>{coords}</Coordinates></Piece></RectilinearGrid>\n"
            "</VTKFile>\n"
        )


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("bpfile", help="gray-scott output, e.g. gs.bp")
    ap.add_argument("outdir", nargs="?", default="gs-vtr", help="output directory (default gs-vtr)")
    ap.add_argument("--every", type=int, default=1, help="convert every Nth output step")
    ap.add_argument("--vars", default="U,V", help="comma separated variables (default U,V)")
    args = ap.parse_args()

    names = args.vars.split(",")
    os.makedirs(args.outdir, exist_ok=True)
    base = os.path.splitext(os.path.basename(os.path.normpath(args.bpfile)))[0]
    entries = []

    with Stream(args.bpfile, "r") as s:
        for i, st in enumerate(s.steps()):
            if i % args.every:
                continue
            avail = st.available_variables()
            if "coords_x" not in avail:
                sys.exit("No coords_x/y/z in this file: it was not written on a rectilinear grid.")
            x, y, z = (np.asarray(st.read(f"coords_{a}")) for a in "xyz")
            sim_step = int(np.asarray(st.read("step")).ravel()[0]) if "step" in avail else i
            fields = {n: np.asarray(st.read(n)) for n in names}  # shape (nz, ny, nx)
            shape = next(iter(fields.values())).shape
            cell_data = (len(z) - 1, len(y) - 1, len(x) - 1) == shape
            if not cell_data and (len(z), len(y), len(x)) != shape:
                sys.exit(f"Coordinate lengths {(len(x), len(y), len(z))} do not match data {shape}")
            fname = f"{base}_{i:05d}.vtr"
            # numpy C order of (z, y, x) flattens with x fastest, as VTK expects
            write_vtr(
                os.path.join(args.outdir, fname),
                x,
                y,
                z,
                {n: f.ravel() for n, f in fields.items()},
                cell_data,
            )
            entries.append((sim_step, fname))
            print(f"step {sim_step}: wrote {fname}")

    pvd = os.path.join(args.outdir, f"{base}.pvd")
    with open(pvd, "w", encoding="utf-8") as f:
        f.write('<?xml version="1.0"?>\n<VTKFile type="Collection" version="0.1">\n<Collection>\n')
        for t, fname in entries:
            f.write(f'<DataSet timestep="{t}" file="{fname}"/>\n')
        f.write("</Collection>\n</VTKFile>\n")
    print(f"open {pvd} in ParaView")


if __name__ == "__main__":
    main()
