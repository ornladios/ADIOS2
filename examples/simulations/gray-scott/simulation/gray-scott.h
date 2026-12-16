/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __GRAY_SCOTT_H__
#define __GRAY_SCOTT_H__

#include <random>
#include <vector>

#include <mpi.h>

#include "settings.h"

class GrayScott
{
public:
    // Dimension of process grid
    size_t npx, npy, npz;
    // Coordinate of this rank in process grid
    size_t px, py, pz;
    // Dimension of local array
    size_t size_x, size_y, size_z;
    // Offset of local array in the global array
    size_t offset_x, offset_y, offset_z;

    GrayScott(const Settings &settings, MPI_Comm comm);
    ~GrayScott();

    void init();
    void iterate();
    void restart(std::vector<double> &u, std::vector<double> &v);

    // ---- Rectilinear grid support ----
    // grid_type="uniform" keeps the original unit-spacing grid and code path. With
    // grid_type="rectilinear" the cubic domain [0, domain_size]^3 is divided into L cells
    // per axis whose widths vary smoothly (see face_pos), identically along x, y and z.
    // The solution lives at cell centers; the same L+1 cell-face positions are used on
    // every rank, so coordinates can be queried without communication.
    bool is_rectilinear() const { return rectilinear; }
    // Physical edge length of the domain (equals L for the default unit spacing)
    double domain_length() const { return domain_L; }
    // Global cell-face positions, L+1 values. `axis` is unused for now because all three
    // axes share one mapping; it is kept so per-axis stretching can be added later.
    std::vector<double> face_coords(int axis) const;
    // Global cell-center positions, L values (what the writer outputs as point coordinates
    // for Fides/ParaView). `axis` is unused, as above.
    std::vector<double> center_coords(int axis) const;
    // Largest dt for which explicit Euler diffusion is stable on this grid (set by the
    // smallest cell). Collective over `comm`: every rank must call it.
    double max_stable_dt() const;

    const std::vector<double> &u_ghost() const;
    const std::vector<double> &v_ghost() const;

    std::vector<double> u_noghost() const;
    std::vector<double> v_noghost() const;

    void u_noghost(double *u_no_ghost) const;
    void v_noghost(double *v_no_ghost) const;

protected:
    Settings settings;

    std::vector<double> u, v, u2, v2;

    // Grid geometry, filled by init_grid(). Index [a] is the axis (0=x, 1=y, 2=z).
    bool rectilinear = false;
    double domain_L = 0.0;  // physical domain edge length
    double stretch_a = 0.0; // stretch parameter in use (0 for uniform spacing)
    // Per axis, for this rank's local cells including the ghost layer (index 0..size+1):
    // cell center position and cell width.
    std::vector<double> cen[3], wid[3];
    // Per axis, for local cells 1..size: finite-volume Laplacian coefficients for the
    // neighbor below/above, lm = 1/(w_i*(c_i-c_{i-1})) and lp = 1/(w_i*(c_{i+1}-c_i)).
    // On a unit grid both are 1, which recovers the original 7-point stencil.
    std::vector<double> lm[3], lp[3];
    // Global position of cell face j along an axis. Defined for any integer j (also -1
    // and L+1, needed for ghost cells) by periodic extension of the mapping.
    double face_pos(long j) const;
    // Compute cen/wid/lm/lp for this rank. Must run after init_mpi() (needs offsets/sizes).
    void init_grid();

    int rank, procs;
    int west, east, up, down, north, south;
    MPI_Comm comm;
    MPI_Comm cart_comm;

    // MPI datatypes for halo exchange
    MPI_Datatype xy_face_type;
    MPI_Datatype xz_face_type;
    MPI_Datatype yz_face_type;

    std::random_device rand_dev;
    std::mt19937 mt_gen;
    std::uniform_real_distribution<double> uniform_dist;

    // Setup cartesian communicator data types
    void init_mpi();
    // Setup initial conditions
    void init_field();

    // Progess simulation for one timestep
    void calc(const std::vector<double> &u, const std::vector<double> &v, std::vector<double> &u2,
              std::vector<double> &v2);
    // Compute reaction term for U
    double calcU(double tu, double tv) const;
    // Compute reaction term for V
    double calcV(double tu, double tv) const;
    // Compute laplacian of field s at (ix, iy, iz)
    double laplacian(int ix, int iy, int iz, const std::vector<double> &s) const;

    // Exchange faces with neighbors
    void exchange(std::vector<double> &u, std::vector<double> &v) const;
    // Exchange XY faces with north/south
    void exchange_xy(std::vector<double> &local_data) const;
    // Exchange XZ faces with up/down
    void exchange_xz(std::vector<double> &local_data) const;
    // Exchange YZ faces with west/east
    void exchange_yz(std::vector<double> &local_data) const;

    // Return a copy of data with ghosts removed
    std::vector<double> data_noghost(const std::vector<double> &data) const;

    // pointer version
    void data_noghost(const std::vector<double> &data, double *no_ghost) const;

    // Check if point is included in my subdomain
    inline bool is_inside(int x, int y, int z) const
    {
        if (x < static_cast<int>(offset_x))
            return false;
        if (x >= static_cast<int>(offset_x + size_x))
            return false;
        if (y < static_cast<int>(offset_y))
            return false;
        if (y >= static_cast<int>(offset_y + size_y))
            return false;
        if (z < static_cast<int>(offset_z))
            return false;
        if (z >= static_cast<int>(offset_z + size_z))
            return false;

        return true;
    }
    // Convert global coordinate to local index
    inline int g2i(int gx, int gy, int gz) const
    {
        const int x = static_cast<int>(gx - offset_x);
        const int y = static_cast<int>(gy - offset_y);
        const int z = static_cast<int>(gz - offset_z);

        return l2i(x + 1, y + 1, z + 1);
    }
    // Convert local coordinate to local index
    inline int l2i(int x, int y, int z) const
    {
        return static_cast<int>(x + y * (size_x + 2) + z * (size_x + 2) * (size_y + 2));
    }

private:
    void data_no_ghost_common(const std::vector<double> &data, double *data_no_ghost) const;
};

#endif
