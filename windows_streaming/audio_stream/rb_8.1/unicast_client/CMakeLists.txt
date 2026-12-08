#
# Copyright (c) 2023 Nordic Semiconductor
#
# SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
#

target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/main.c)

# Ripple: laptop/ESP32-controlled scanning and connection (unicast_client/ripple/)
target_sources(app PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/ripple/ripple_sm.c
  ${CMAKE_CURRENT_SOURCE_DIR}/ripple/ripple_link.c
  ${CMAKE_CURRENT_SOURCE_DIR}/ripple/ripple_scan.c
)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/ripple)
# keys.h (struct bt_keys) for ripple_sm.c drop_stored_ltk()
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/bluetooth/host)
# Applies to every app source, including bt_mgmt.c and main.c
target_compile_definitions(app PRIVATE RIPPLE_CONTROL=1)
