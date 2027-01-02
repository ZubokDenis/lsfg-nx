# Copyright 2026 PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(lsfg_prepare_v4 source/main.cpp)
target_link_libraries(
    lsfg_prepare_v4
    PRIVATE
        lsfg-shared
        lsfg::dksh
        lsfg::pe
        lsfg::translate
        lsfg::version
        lsfg_project_options
)

nx_create_nro(
    lsfg_prepare_v4_nro
    TARGET lsfg_prepare_v4
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/prepare-lsfg4.nro"
)
