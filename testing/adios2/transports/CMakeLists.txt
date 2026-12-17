# SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
#
# SPDX-License-Identifier: Apache-2.0

#------------------------------------------------------------------------------#
# Distributed under the OSI-approved Apache License, Version 2.0.  See
# accompanying file Copyright.txt for details.
#------------------------------------------------------------------------------#

gtest_add_tests_helper(File MPI_NONE "" Transports. "")
if(ADIOS2_HAVE_CURL)
  target_link_libraries(Test.Transports.File.Serial CURL::libcurl)
endif()
