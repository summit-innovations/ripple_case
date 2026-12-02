#
# Copyright (c) 2023 Nordic Semiconductor
#
# SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
#

target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/main.c)

target_sources(app PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/ripple/ripple_sm.c
  ${CMAKE_CURRENT_SOURCE_DIR}/ripple/ripple_link.c
  ${CMAKE_CURRENT_SOURCE_DIR}/ripple/ripple_scan.c
)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/ripple)
# target_compile_definitions(app PRIVATE RIPPLE_CONTROL=1)