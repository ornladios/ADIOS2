/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __SETTINGS_H__
#define __SETTINGS_H__

#include <string>

struct Settings
{
    size_t L;
    int steps;
    int plotgap;
    double F;
    double k;
    double dt;
    double Du;
    double Dv;
    double noise;
    std::string output;
    bool checkpoint;
    int checkpoint_freq;
    std::string checkpoint_output;
    bool restart;
    std::string restart_input;
    std::string adios_config;
    bool adios_span;
    bool adios_memory_selection;
    std::string mesh_type;
    // "uniform" (default, unit spacing) or "rectilinear" (non-uniform spacing)
    std::string grid_type;
    // Physical edge length of the cubic domain. 0 means "use L" (unit mean spacing).
    double domain_size;
    // Rectilinear only, in [0,1): 0 = uniform spacing; larger values refine the
    // center of the domain. Center/edge spacing ratio is (1-stretch)/(1+stretch).
    double stretch;
    // Rectilinear only: half-width of the initial seed cube in physical units.
    // 0 means 6 * (domain_size / L), i.e. 6 cells on a uniform grid.
    double seed_half_width;

    Settings();
    static Settings from_json(const std::string &fname);
};

#endif
