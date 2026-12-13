# SPDX-License-Identifier: Apache-2.0
# Hardware fixtures start from the same debug firmware and append their own overrides.
get_filename_component(zlrs_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(CONF_FILE "${zlrs_root}/app/prj.conf" "${zlrs_root}/app/debug.conf")
set(DTC_OVERLAY_FILE "${zlrs_root}/app/debug.overlay")
