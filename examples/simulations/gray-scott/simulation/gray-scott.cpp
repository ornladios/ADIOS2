/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "gray-scott.h"

#include <algorithm>
#include <cmath>
#include <mpi.h>
#include <random>
#include <stdexcept> // runtime_error
#include <vector>

GrayScott::GrayScott(const Settings &settings, MPI_Comm comm)
: settings(settings), comm(comm), rand_dev(), mt_gen(rand_dev()), uniform_dist(-1.0, 1.0)
{
}

GrayScott::~GrayScott()
{
    MPI_Comm_free(&cart_comm);
    MPI_Type_free(&xy_face_type);
    MPI_Type_free(&xz_face_type);
    MPI_Type_free(&yz_face_type);
}

void GrayScott::init()
{
    init_mpi();
    init_grid();
    init_field();
}

void GrayScott::iterate()
{
    exchange(u, v);
    calc(u, v, u2, v2);

    u.swap(u2);
    v.swap(v2);
}

void GrayScott::restart(std::vector<double> &u_in, std::vector<double> &v_in)
{
    auto expected_len = (size_x + 2) * (size_y + 2) * (size_z + 2);
    if (u_in.size() == expected_len)
    {
        u = u_in;
        v = v_in;
    }
    else
    {
        throw std::runtime_error("Restart with incompatible array size, expected " +
                                 std::to_string(expected_len) + " got " +
                                 std::to_string(u_in.size()) + " elements");
    }
}

const std::vector<double> &GrayScott::u_ghost() const { return u; }

const std::vector<double> &GrayScott::v_ghost() const { return v; }

std::vector<double> GrayScott::u_noghost() const { return data_noghost(u); }

std::vector<double> GrayScott::v_noghost() const { return data_noghost(v); }

void GrayScott::u_noghost(double *u_no_ghost) const { data_noghost(u, u_no_ghost); }

void GrayScott::v_noghost(double *v_no_ghost) const { data_noghost(v, v_no_ghost); }

std::vector<double> GrayScott::data_noghost(const std::vector<double> &data) const
{
    std::vector<double> buf(size_x * size_y * size_z);
    data_no_ghost_common(data, buf.data());
    return buf;
}

void GrayScott::data_noghost(const std::vector<double> &data, double *data_no_ghost) const
{
    data_no_ghost_common(data, data_no_ghost);
}

double GrayScott::face_pos(long j) const
{
    // Smooth, periodic coordinate map x(s) = D * (s + a*sin(2 pi s)/(2 pi)) with s = j/L,
    // D = domain size and a = stretch in [0,1). The cell width is proportional to
    // dx/ds = D*(1 + a*cos(2 pi s)): smallest at the domain center (s=0.5), largest at the
    // edges, and periodic in j so the grid wraps consistently across periodic boundaries.
    // a = 0 gives uniform spacing D/L.
    const double pi = 3.14159265358979323846;
    const double s = static_cast<double>(j) / static_cast<double>(settings.L);
    return domain_L * (s + stretch_a * std::sin(2.0 * pi * s) / (2.0 * pi));
}

std::vector<double> GrayScott::face_coords(int axis) const
{
    (void)axis; // same mapping on all axes (see header)
    std::vector<double> f(settings.L + 1);
    for (size_t j = 0; j <= settings.L; j++)
        f[j] = face_pos(static_cast<long>(j));
    return f;
}

std::vector<double> GrayScott::center_coords(int axis) const
{
    (void)axis; // same mapping on all axes (see header)
    // center of cell j = midpoint of its two faces
    std::vector<double> c(settings.L);
    for (size_t j = 0; j < settings.L; j++)
        c[j] = 0.5 * (face_pos(static_cast<long>(j)) + face_pos(static_cast<long>(j) + 1));
    return c;
}

void GrayScott::init_grid()
{
    rectilinear = (settings.grid_type == "rectilinear");
    // domain_size=0 means "use L", i.e. unit mean spacing as in the original code
    domain_L = settings.domain_size > 0.0 ? settings.domain_size : static_cast<double>(settings.L);
    stretch_a = rectilinear ? settings.stretch : 0.0;

    const size_t sz[3] = {size_x, size_y, size_z};
    const size_t off[3] = {offset_x, offset_y, offset_z};
    for (int a = 0; a < 3; a++)
    {
        const size_t n = sz[a] + 2;
        cen[a].assign(n, 0.0);
        wid[a].assign(n, 0.0);
        lm[a].assign(n, 0.0);
        lp[a].assign(n, 0.0);
        // Local index i maps to global cell g = offset + i - 1, so i = 0 and i = size + 1 are
        // the ghost cells owned by the neighbors (wrapping periodically through face_pos).
        // Geometry is computed locally, so no communication is needed for it.
        for (size_t i = 0; i < n; i++)
        {
            const long g = static_cast<long>(off[a]) + static_cast<long>(i) - 1;
            const double f0 = face_pos(g), f1 = face_pos(g + 1);
            cen[a][i] = 0.5 * (f0 + f1);
            wid[a][i] = f1 - f0;
        }
        // Flux through a face is (u_neighbor - u)/distance_between_centers; dividing by the
        // cell width w_i converts the flux difference into a rate of change of cell i.
        for (size_t i = 1; i + 1 < n; i++)
        {
            lm[a][i] = 1.0 / (wid[a][i] * (cen[a][i] - cen[a][i - 1]));
            lp[a][i] = 1.0 / (wid[a][i] * (cen[a][i + 1] - cen[a][i]));
        }
    }
}

double GrayScott::max_stable_dt() const
{
    // Gershgorin bound on the diffusion operator: its eigenvalues are >= -2*sum_axes(lm+lp),
    // so explicit Euler needs dt * Deff * 2*sum_axes(lm+lp) <= 2, where Deff = max(Du,Dv)/6
    // (the factor 1/6 is inherited from the original 7-point stencil normalization).
    const double deff = std::max(settings.Du, settings.Dv) / 6.0;
    double worst = 0.0;
    for (size_t z = 1; z <= size_z; z++)
        for (size_t y = 1; y <= size_y; y++)
            for (size_t x = 1; x <= size_x; x++)
            {
                const double r = lm[0][x] + lp[0][x] + lm[1][y] + lp[1][y] + lm[2][z] + lp[2][z];
                worst = std::max(worst, r);
            }
    MPI_Allreduce(MPI_IN_PLACE, &worst, 1, MPI_DOUBLE, MPI_MAX, comm);
    return worst > 0.0 ? 1.0 / (deff * worst) : 0.0;
}

void GrayScott::init_field()
{
    const int V = static_cast<int>((size_x + 2) * (size_y + 2) * (size_z + 2));
    u.resize(V, 1.0);
    v.resize(V, 0.0);
    u2.resize(V, 0.0);
    v2.resize(V, 0.0);

    if (rectilinear)
    {
        // Seed by physical position so the pattern is independent of the resolution.
        // (The uniform path below seeds by cell index as before. For odd L the two differ by
        // one cell: the index-based seed is off-center, this one is symmetric.)
        const double half = settings.seed_half_width > 0.0
                                ? settings.seed_half_width
                                : 6.0 * domain_L / static_cast<double>(settings.L);
        const double mid = 0.5 * domain_L;
        for (size_t z = 1; z <= size_z; z++)
            for (size_t y = 1; y <= size_y; y++)
                for (size_t x = 1; x <= size_x; x++)
                {
                    if (std::abs(cen[0][x] - mid) < half && std::abs(cen[1][y] - mid) < half &&
                        std::abs(cen[2][z] - mid) < half)
                    {
                        const int i =
                            l2i(static_cast<int>(x), static_cast<int>(y), static_cast<int>(z));
                        u[i] = 0.25;
                        v[i] = 0.33;
                    }
                }
        return;
    }

    const int d = 6;
    const auto settingsL = static_cast<int>(settings.L);
    for (int z = settingsL / 2 - d; z < settingsL / 2 + d; z++)
    {
        for (int y = settingsL / 2 - d; y < settingsL / 2 + d; y++)
        {
            for (int x = settingsL / 2 - d; x < settingsL / 2 + d; x++)
            {
                if (!is_inside(x, y, z))
                    continue;
                int i = g2i(x, y, z);
                u[i] = 0.25;
                v[i] = 0.33;
            }
        }
    }
}

double GrayScott::calcU(double tu, double tv) const
{
    return -tu * tv * tv + settings.F * (1.0 - tu);
}

double GrayScott::calcV(double tu, double tv) const
{
    return tu * tv * tv - (settings.F + settings.k) * tv;
}

double GrayScott::laplacian(int x, int y, int z, const std::vector<double> &s) const
{
    // Uniform grid: the original stencil below is used unchanged (bit-for-bit as before).
    if (rectilinear)
    {
        // Finite-volume Laplacian with non-uniform spacing, scaled by 1/6 so that a
        // uniform unit-spacing grid reproduces the original stencil exactly.
        const double c = s[l2i(x, y, z)];
        double r = lp[0][x] * (s[l2i(x + 1, y, z)] - c) + lm[0][x] * (s[l2i(x - 1, y, z)] - c);
        r += lp[1][y] * (s[l2i(x, y + 1, z)] - c) + lm[1][y] * (s[l2i(x, y - 1, z)] - c);
        r += lp[2][z] * (s[l2i(x, y, z + 1)] - c) + lm[2][z] * (s[l2i(x, y, z - 1)] - c);
        return r / 6.0;
    }
    double ts = 0.0;
    ts += s[l2i(x - 1, y, z)];
    ts += s[l2i(x + 1, y, z)];
    ts += s[l2i(x, y - 1, z)];
    ts += s[l2i(x, y + 1, z)];
    ts += s[l2i(x, y, z - 1)];
    ts += s[l2i(x, y, z + 1)];
    ts += -6.0 * s[l2i(x, y, z)];

    return ts / 6.0;
}

void GrayScott::calc(const std::vector<double> &u, const std::vector<double> &v,
                     std::vector<double> &u2, std::vector<double> &v2)
{
    for (int z = 1, sizeZ = static_cast<int>(size_z); z < sizeZ + 1; z++)
    {
        for (int y = 1, sizeY = static_cast<int>(size_y); y < sizeY + 1; y++)
        {
            for (int x = 1, sizeX = static_cast<int>(size_x); x < sizeX + 1; x++)
            {
                const int i = l2i(x, y, z);
                double du = 0.0;
                double dv = 0.0;
                du = settings.Du * laplacian(x, y, z, u);
                dv = settings.Dv * laplacian(x, y, z, v);
                du += calcU(u[i], v[i]);
                dv += calcV(u[i], v[i]);
                du += settings.noise * uniform_dist(mt_gen);
                u2[i] = u[i] + du * settings.dt;
                v2[i] = v[i] + dv * settings.dt;
            }
        }
    }
}

void GrayScott::init_mpi()
{
    int dims[3] = {};
    const int periods[3] = {1, 1, 1};
    int coords[3] = {};

    MPI_Comm_rank(comm, &rank);
    MPI_Comm_size(comm, &procs);

    MPI_Dims_create(procs, 3, dims);
    npx = dims[0];
    npy = dims[1];
    npz = dims[2];

    MPI_Cart_create(comm, 3, dims, periods, 0, &cart_comm);
    MPI_Cart_coords(cart_comm, rank, 3, coords);
    px = coords[0];
    py = coords[1];
    pz = coords[2];

    size_x = settings.L / npx;
    size_y = settings.L / npy;
    size_z = settings.L / npz;

    if (px < settings.L % npx)
    {
        size_x++;
    }
    if (py < settings.L % npy)
    {
        size_y++;
    }
    if (pz < settings.L % npz)
    {
        size_z++;
    }

    offset_x = (settings.L / npx * px) + std::min(settings.L % npx, px);
    offset_y = (settings.L / npy * py) + std::min(settings.L % npy, py);
    offset_z = (settings.L / npz * pz) + std::min(settings.L % npz, pz);

    MPI_Cart_shift(cart_comm, 0, 1, &west, &east);
    MPI_Cart_shift(cart_comm, 1, 1, &down, &up);
    MPI_Cart_shift(cart_comm, 2, 1, &south, &north);

    // XY faces: size_x * (size_y + 2)
    MPI_Type_vector(static_cast<int>(size_y) + 2, static_cast<int>(size_x),
                    static_cast<int>(size_x + 2), MPI_DOUBLE, &xy_face_type);
    MPI_Type_commit(&xy_face_type);

    // XZ faces: size_x * size_z
    MPI_Type_vector(static_cast<int>(size_z), static_cast<int>(size_x),
                    static_cast<int>((size_x + 2) * (size_y + 2)), MPI_DOUBLE, &xz_face_type);
    MPI_Type_commit(&xz_face_type);

    // YZ faces: (size_y + 2) * (size_z + 2)
    MPI_Type_vector(static_cast<int>((size_y + 2) * (size_z + 2)), 1, static_cast<int>(size_x + 2),
                    MPI_DOUBLE, &yz_face_type);
    MPI_Type_commit(&yz_face_type);
}

void GrayScott::exchange_xy(std::vector<double> &local_data) const
{
    MPI_Status st;

    // Send XY face z=size_z to north and receive z=0 from south
    MPI_Sendrecv(&local_data[l2i(1, 0, static_cast<int>(size_z))], 1, xy_face_type, north, 1,
                 &local_data[l2i(1, 0, 0)], 1, xy_face_type, south, 1, cart_comm, &st);
    // Send XY face z=1 to south and receive z=size_z+1 from north
    MPI_Sendrecv(&local_data[l2i(1, 0, 1)], 1, xy_face_type, south, 1,
                 &local_data[l2i(1, 0, static_cast<int>(size_z + 1))], 1, xy_face_type, north, 1,
                 cart_comm, &st);
}

void GrayScott::exchange_xz(std::vector<double> &local_data) const
{
    MPI_Status st;

    // Send XZ face y=size_y to up and receive y=0 from down
    MPI_Sendrecv(&local_data[l2i(1, static_cast<int>(size_y), 1)], 1, xz_face_type, up, 2,
                 &local_data[l2i(1, 0, 1)], 1, xz_face_type, down, 2, cart_comm, &st);
    // Send XZ face y=1 to down and receive y=size_y+1 from up
    MPI_Sendrecv(&local_data[l2i(1, 1, 1)], 1, xz_face_type, down, 2,
                 &local_data[l2i(1, static_cast<int>(size_y + 1), 1)], 1, xz_face_type, up, 2,
                 cart_comm, &st);
}

void GrayScott::exchange_yz(std::vector<double> &local_data) const
{
    MPI_Status st;

    // Send YZ face x=size_x to east and receive x=0 from west
    MPI_Sendrecv(&local_data[l2i(static_cast<int>(size_x), 0, 0)], 1, yz_face_type, east, 3,
                 &local_data[l2i(0, 0, 0)], 1, yz_face_type, west, 3, cart_comm, &st);
    // Send YZ face x=1 to west and receive x=size_x+1 from east
    MPI_Sendrecv(&local_data[l2i(1, 0, 0)], 1, yz_face_type, west, 3,
                 &local_data[l2i(static_cast<int>(size_x + 1), 0, 0)], 1, yz_face_type, east, 3,
                 cart_comm, &st);
}

void GrayScott::exchange(std::vector<double> &u, std::vector<double> &v) const
{
    exchange_xy(u);
    exchange_xz(u);
    exchange_yz(u);

    exchange_xy(v);
    exchange_xz(v);
    exchange_yz(v);
}

void GrayScott::data_no_ghost_common(const std::vector<double> &data, double *data_no_ghost) const
{
    for (int z = 1, sizeZ = static_cast<int>(size_z); z < sizeZ + 1; z++)
    {
        for (int y = 1, sizeY = static_cast<int>(size_y); y < sizeY + 1; y++)
        {
            for (int x = 1, sizeX = static_cast<int>(size_x); x < sizeX + 1; x++)
            {
                data_no_ghost[(x - 1) + (y - 1) * size_x + (z - 1) * size_x * size_y] =
                    data[l2i(x, y, z)];
            }
        }
    }
}
