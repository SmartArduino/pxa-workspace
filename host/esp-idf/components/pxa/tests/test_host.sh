#!/usr/bin/env bash
set -euo pipefail

tests_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
component_dir=$(cd "$tests_dir/.." && pwd)
project_dir=$(cd "$component_dir/../../../.." && pwd)
pxa_system_dir=${PXSYS_ROOT:-"$project_dir/deps/pxa-system"}
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/pxa-esp-host-tests.XXXXXX")
trap 'rm -rf -- "$build_dir"' EXIT

python3 "$project_dir/host/esp-idf/components/pxa_product/tests/test_startup.py"
python3 "$project_dir/host/esp-idf/components/pxa_product/tests/test_storage_startup.py"
python3 "$tests_dir/test_native_move_ui.py"
python3 "$tests_dir/test_native_file_ui.py"
python3 "$tests_dir/test_legacy_catalog.py"
python3 "$tests_dir/test_card_catalog.py"
python3 "$tests_dir/test_builtin_catalog.py"
python3 "$tests_dir/test_package_deploy.py"
python3 "$tests_dir/test_resource_placement.py"
python3 "$tests_dir/test_graceful_stop.py"
python3 "$tests_dir/test_stop_cleanup.py"
python3 "$tests_dir/test_store_self_update.py"
python3 "$tests_dir/test_runtime_info.py"
python3 "$tests_dir/test_runtime_retry.py"
python3 "$tests_dir/test_system_reply.py"
python3 "$tests_dir/test_raster_split.py"
python3 "$tests_dir/test_littlefs_usage.py"
python3 "$project_dir/host/esp-idf/components/pxa_system_esp/tests/test_launch_queue.py"
python3 "$project_dir/host/esp-idf/components/pxa_system_esp/tests/test_catalog_sync.py"
bash "$tests_dir/test_storage_worker.sh"

cc_flags=(-std=c99 -Wall -Wextra -Wpedantic -Werror)
cxx_flags=(-std=c++17 -Wall -Wextra -Werror)
libpxa_options=()
if [[ ${PXA_TEST_SANITIZERS:-0} == 1 ]]; then
  sanitizer_flags=(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
  cc_flags+=("${sanitizer_flags[@]}")
  cxx_flags+=("${sanitizer_flags[@]}")
  libpxa_options+=("-DCMAKE_C_FLAGS=${sanitizer_flags[*]}")
fi
adapter_includes=(
  -I"$tests_dir/esp_stubs"
  -I"$component_dir/src/runtime"
  -I"$component_dir/src/services"
  -I"$component_dir/src/package"
  -I"$component_dir/src/ui"
  -I"$component_dir/include"
  -I"$project_dir/host/esp-idf/components/pxa_render_accel/include"
  -I"$pxa_system_dir/libpxa/include"
  -I"$pxa_system_dir/libpxa/adapters/include"
  -I"$pxa_system_dir/libpxa/adapters/network"
)

build_and_run() {
  local name=$1
  shift
  cc "${cc_flags[@]}" "$@" -o "$build_dir/$name"
  # Device mount buffers are intentionally small. Run fixtures inside the
  # artifact directory with short relative mounts, even with a long TMPDIR.
  (cd "$build_dir" && "./$name")
}

c++ "${cxx_flags[@]}" "${adapter_includes[@]}" "$tests_dir/pxa_aac_buffers_test.cc" -o "$build_dir/aac_buffers"
"$build_dir/aac_buffers"

build_and_run icon_qoi "${adapter_includes[@]}" "$tests_dir/pxa_esp_icon_qoi_test.c"
build_and_run launcher_index "${adapter_includes[@]}" "$tests_dir/pxa_esp_launcher_index_test.c" -pthread -lcrypto
build_and_run resource_policy "$tests_dir/resource_policy_test.c"
cc "${cc_flags[@]}" "${adapter_includes[@]}" "$tests_dir/pxa_esp_video_abi_test.c" \
  "$component_dir/src/services/pxa_esp_video.c" -o "$build_dir/video_abi"
for size_index in {0..6}; do "$build_dir/video_abi" "$size_index"; done
build_and_run ui_event_text \
  "${adapter_includes[@]}" "$tests_dir/pxa_host_ui_event_text_test.c"
build_and_run maintenance \
  -I"$component_dir/src/runtime" "$tests_dir/pxa_host_maintenance_test.c"
build_and_run main_loop \
  "${adapter_includes[@]}" "$tests_dir/pxa_host_main_loop_test.c"
build_and_run management -DESP_PLATFORM=1 -DCONFIG_PXA_ENABLED=1 \
  "${adapter_includes[@]}" "$tests_dir/pxa_host_management_test.c"
build_and_run window_metrics \
  "${adapter_includes[@]}" "$tests_dir/pxa_host_window_metrics_test.c"
build_and_run container_fetch \
  "${adapter_includes[@]}" "$tests_dir/pxa_esp_container_fetch_test.c" \
  "$component_dir/src/package/pxa_esp_container_fetch.c" \
  "$component_dir/src/services/pxa_esp_wifi_transfer.c" -pthread

build_and_run http_exchange \
  "${adapter_includes[@]}" "$tests_dir/pxa_esp_http_exchange_test.c"

profile_version=$(<"$pxa_system_dir/VERSION")
for target in ESP32S3 ESP32S31 ESP32P4 UNKNOWN; do
  reuse_flags=()
  if [[ $target == ESP32P4 || $target == ESP32S31 ]]; then reuse_flags=(-DPXA_ESP_HTTP_REUSE=1); fi
  build_and_run "net_backend_$target" "${reuse_flags[@]}" "-DCONFIG_IDF_TARGET_$target=1" -DCONFIG_SPIRAM=1 \
    "-DPXA_TEST_PROFILE_VERSION=\"$profile_version\"" "${adapter_includes[@]}" "$tests_dir/pxa_esp_net_backend_test.c" \
    "$component_dir/src/services/pxa_esp_wifi_transfer.c" -pthread \
    "$pxa_system_dir/libpxa/src/services/net/http_stream.c" \
    "$pxa_system_dir/libpxa/src/services/net/socket_stream.c" \
    "$pxa_system_dir/libpxa/src/services/net/net_validate.c" \
    "$pxa_system_dir/libpxa/src/core/wire.c"
done

build_and_run activation_arena \
  -I"$component_dir/src/runtime" \
  "$tests_dir/pxa_host_activation_arena_test.c" \
  "$component_dir/src/runtime/pxa_host_activation_arena.c"
build_and_run clock_slots \
  -I"$component_dir/src/runtime" \
  "$tests_dir/pxa_host_clock_slots_test.c" \
  "$component_dir/src/runtime/pxa_host_clock_slots.c"
build_and_run raster_handoff \
  -I"$component_dir/src/services" -pthread "$tests_dir/pxa_raster_handoff_test.c"
python3 "$tests_dir/test_raster_workers.py"
build_and_run controller_state \
  -I"$component_dir/src/runtime" "$tests_dir/pxa_host_controller_state_test.c"
build_and_run pointer_mailbox \
  -I"$component_dir/src/runtime" \
  "$tests_dir/pxa_host_pointer_mailbox_test.c" \
  "$component_dir/src/runtime/pxa_host_pointer_mailbox.c"
build_and_run identity_match \
  -I"$component_dir/src/package" "$tests_dir/pxa_package_identity_match_test.c"
build_and_run app_locators \
  -I"$component_dir/src/package" -I"$pxa_system_dir/libpxa/include" \
  "$tests_dir/pxa_app_locators_test.c" "$component_dir/src/package/pxa_app_locators.c"
build_and_run private_data_move \
  -I"$component_dir/src/package" -I"$pxa_system_dir/libpxa/include" \
  "$tests_dir/pxa_private_data_move_test.c"
build_and_run locator_migration \
  -I"$component_dir/src/package" -I"$pxa_system_dir/libpxa/include" \
  "$tests_dir/pxa_locator_migration_test.c" "$component_dir/src/package/pxa_locator_migration.c" \
  "$component_dir/src/package/pxa_app_locators.c"
if pkg-config --exists libcjson; then
  build_and_run publisher_profile \
    -I"$component_dir/src/package" -I"$pxa_system_dir/libpxa/include" \
    $(pkg-config --cflags libcjson) "$tests_dir/pxa_publisher_profile_test.c" \
    "$component_dir/src/package/pxa_publisher_profile.c" $(pkg-config --libs libcjson)
fi
build_and_run store_policy \
  -I"$component_dir/src/runtime" \
  -I"$component_dir/src/package" \
  -I"$pxa_system_dir/libpxa/include" \
  -I"$pxa_system_dir/libpxa/adapters/include" \
  "$tests_dir/pxa_esp_store_policy_test.c"
build_and_run storage_path_policy \
    "$tests_dir/pxa_esp_storage_path_policy_test.c"
build_and_run legacy_permissions -DESP_PLATFORM=1 \
  '-DCONFIG_PXA_MOUNT_POINT="legacy-permissions"' \
  '-DCONFIG_PXA_STATE_ROOT="pxa-state"' \
  "${adapter_includes[@]}" "$tests_dir/pxa_esp_legacy_permission_test.c" -lmbedcrypto -pthread
build_and_run media_path \
    "$tests_dir/pxa_esp_media_path_test.c"
build_and_run install_space \
  -I"$pxa_system_dir/libpxa/include" \
  -I"$pxa_system_dir/libpxa/adapters/include" \
  "$tests_dir/pxa_install_space_test.c"
for legacy_container in 0 1; do
build_and_run "store_download_$legacy_container" -DESP_PLATFORM=1 -DPXA_ENABLE_LEGACY_CONTAINER="$legacy_container" \
  '-DCONFIG_PXA_MOUNT_POINT="store-download"' \
  "${adapter_includes[@]}" "$tests_dir/pxa_esp_store_download_test.c" \
  "$component_dir/src/services/pxa_esp_wifi_transfer.c" -pthread \
  "$pxa_system_dir/libpxa/src/package/container.c" "$pxa_system_dir/libpxa/src/core/wire.c" -lmbedcrypto
done
build_and_run store_cache -DESP_PLATFORM=1 \
  "${adapter_includes[@]}" "$tests_dir/pxa_esp_store_cache_test.c" \
  "$component_dir/src/package/pxa_esp_store_cache.c" \
  "$pxa_system_dir/libpxa/src/core/wire.c" -lcrypto -lmbedcrypto
build_and_run surface_transform \
  -I"$component_dir/include" \
  "$tests_dir/pxa_surface_transform_test.c"
build_and_run disabled_policy \
  -I"$component_dir/src/package" \
  "$tests_dir/pxa_package_disabled_policy_test.c" \
  "$component_dir/src/package/pxa_package_disabled_policy.c"
build_and_run wasi_stdio -DESP_PLATFORM=1 \
  "${adapter_includes[@]}" "$tests_dir/pxa_esp_wasi_stdio_test.c"
build_and_run early_security "${adapter_includes[@]}" "$tests_dir/pxa_esp_security_test.c"
build_and_run directory_handles -DESP_PLATFORM=1 -DCONFIG_LITTLEFS_FCNTL_GET_PATH=0 \
  "${adapter_includes[@]}" -pthread "$tests_dir/pxa_esp_directory_test.c"
build_and_run directory_reentrant -DESP_PLATFORM=1 -DCONFIG_LITTLEFS_FCNTL_GET_PATH=0 \
  "${adapter_includes[@]}" -pthread "$tests_dir/pxa_esp_directory_reentrant_test.c"
build_and_run native_fs_scan -DESP_PLATFORM=1 -DPXA_POSIX_NATIVE_DIR_SCAN=1 \
  -DCONFIG_LITTLEFS_FCNTL_GET_PATH=0 "${adapter_includes[@]}" -pthread \
  "$tests_dir/pxa_esp_fs_scan_test.c" "$pxa_system_dir/libpxa/adapters/tests/fs_tree_test.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_fs.c" \
  "$pxa_system_dir/libpxa/adapters/esp/pxa_esp_posix_shim.c" -Wl,--wrap=readdir
PXA_TEST_UNKNOWN_DIRENT=1 "$build_dir/native_fs_scan"
littlefs_dir="$project_dir/firmware/managed_components/joltwallet__littlefs/src/littlefs"
build_and_run private_image -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR \
  "${adapter_includes[@]}" -I"$littlefs_dir" -pthread \
  "$tests_dir/pxa_esp_image_blockdev_test.c" "$component_dir/src/services/pxa_esp_image_blockdev.c" \
  "$littlefs_dir/lfs.c" "$littlefs_dir/lfs_util.c" \
  "$pxa_system_dir/libpxa/src/package/container.c" "$pxa_system_dir/libpxa/src/core/wire.c" \
  -Wl,--wrap=read -Wl,--wrap=write -Wl,--wrap=fsync

libpxa_build="$build_dir/libpxa"
cmake -S "$pxa_system_dir/libpxa" -B "$libpxa_build" \
  -DPXA_BUILD_TESTS=OFF -DPXA_BUILD_ADAPTERS=OFF "${libpxa_options[@]}" >/dev/null
cmake --build "$libpxa_build" -j2 >/dev/null
# The launcher reader uses the existing libpxa streaming PNG backend without LVGL.
image_dir="$pxa_system_dir/libpxa/adapters/image"
for src in miniz pngle; do
  cc "${cc_flags[@]}" -c "$image_dir/vendor/$src.c" -o "$build_dir/$src.o"
done
build_and_run launcher_reader "${adapter_includes[@]}" -pthread \
  "$tests_dir/pxa_esp_launcher_reader_test.c" "$image_dir/pxa_stream_png.c" \
  "$build_dir/pngle.o" "$build_dir/miniz.o" "$libpxa_build/libpxa.a" -lm
python3 "$tests_dir/test_font_source.py" --libpxa "$libpxa_build/libpxa.a"
python3 "$tests_dir/test_launch_manifest.py" --libpxa "$libpxa_build/libpxa.a"
python3 "$tests_dir/test_legacy_update.py" --libpxa "$libpxa_build/libpxa.a"
python3 "$tests_dir/test_legacy_migration.py" --libpxa "$libpxa_build/libpxa.a"
build_and_run install_approval "${adapter_includes[@]}" \
  "$tests_dir/pxa_esp_install_approval_test.c" "$component_dir/src/package/pxa_esp_install_approval.c" \
  "$libpxa_build/libpxa.a" -lm
build_and_run private_copy "${adapter_includes[@]}" \
  "$tests_dir/pxa_esp_private_copy_test.c" "$component_dir/src/services/pxa_esp_private_copy.c" \
  "$pxa_system_dir/libpxa/adapters/openssl/pxa_openssl.c" "$libpxa_build/libpxa.a" -lcrypto -lm
build_and_run transfer_receipt "${adapter_includes[@]}" -I"$pxa_system_dir/libpxa/adapters/tests" \
  "$tests_dir/pxa_esp_transfer_receipt_test.c" "$libpxa_build/libpxa.a" -lcrypto -lm
build_and_run record_seal "${adapter_includes[@]}" -pthread \
  "$tests_dir/pxa_esp_record_seal_test.c" "$libpxa_build/libpxa.a" -lmbedcrypto -lm
build_and_run package_trust -DESP_PLATFORM=1 -DCONFIG_PXA_TRUST_BUNDLED_DEVELOPMENT_KEY=1 \
  "${adapter_includes[@]}" -pthread "$tests_dir/pxa_esp_package_trust_test.c" \
  "$libpxa_build/libpxa.a" -lm
build_and_run volumes -DESP_PLATFORM=1 -DCONFIG_LITTLEFS_FCNTL_GET_PATH=0 \
  -ffunction-sections -fdata-sections -Wl,--gc-sections \
  "${adapter_includes[@]}" -pthread "$tests_dir/pxa_esp_volumes_test.c" \
  "$component_dir/src/services/pxa_esp_volumes.c" \
  "$pxa_system_dir/libpxa/adapters/esp/pxa_esp_posix_shim.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_volume.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_app_store.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_install_record.c" \
  "$libpxa_build/libpxa.a" -lmbedcrypto -lm
build_and_run fs_roots -DESP_PLATFORM=1 -DCONFIG_LITTLEFS_FCNTL_GET_PATH=0 \
  "-DCONFIG_PXA_MOUNT_POINT=\"$build_dir/scoped\"" '-DCONFIG_PXA_STATE_ROOT="state"' \
  "${adapter_includes[@]}" -pthread "$tests_dir/pxa_esp_fs_roots_test.c" \
  "$component_dir/src/services/pxa_esp_volumes.c" \
  "$component_dir/src/package/pxa_esp_publisher_directory.c" \
  "$pxa_system_dir/libpxa/adapters/esp/pxa_esp_posix_shim.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_volume.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_scoped_fs.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_file_browser.c" \
  "$libpxa_build/libpxa.a" -lcrypto -lmbedcrypto -lm
card_sources=(
  -DESP_PLATFORM=1 -DCONFIG_LITTLEFS_FCNTL_GET_PATH=0
  -ffunction-sections -fdata-sections -Wl,--gc-sections
  "${adapter_includes[@]}" -I"$pxa_system_dir/libpxa/adapters/tests"
  "$component_dir/src/package/pxa_esp_installations.c"
  "$pxa_system_dir/libpxa/adapters/esp/pxa_esp_posix_shim.c"
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_install_record.c"
  "$libpxa_build/libpxa.a" -lcrypto -lpthread -lm
)
build_and_run card_restore -std=c11 "$tests_dir/pxa_esp_card_restore_test.c" "${card_sources[@]}"
build_and_run card_home "$tests_dir/pxa_esp_card_home_test.c" "$component_dir/src/package/pxa_esp_card_home.c" "${card_sources[@]}"
build_and_run publisher_directory -Drenameat=pxa_test_fat_renameat "${adapter_includes[@]}" -I"$pxa_system_dir/libpxa/adapters/tests" \
  "$tests_dir/pxa_esp_publisher_directory_test.c" "$component_dir/src/package/pxa_esp_publisher_directory.c" \
  "$libpxa_build/libpxa.a" -lcrypto
build_and_run app_storage -DESP_PLATFORM=1 -DCONFIG_LITTLEFS_FCNTL_GET_PATH=0 \
  -DLFS_NO_DEBUG -DLFS_NO_WARN -DLFS_NO_ERROR \
  "${adapter_includes[@]}" -I"$littlefs_dir" -I"$pxa_system_dir/libpxa/adapters/tests" -pthread \
  "$tests_dir/pxa_esp_app_storage_test.c" "$component_dir/src/services/pxa_esp_app_storage.c" \
  "$component_dir/src/package/pxa_esp_publisher_directory.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_app_home.c" \
  "$component_dir/src/services/pxa_esp_image_blockdev.c" "$component_dir/src/services/pxa_esp_volumes.c" \
  "$pxa_system_dir/libpxa/adapters/esp/pxa_esp_posix_shim.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_volume.c" \
  "$littlefs_dir/lfs.c" "$littlefs_dir/lfs_util.c" "$libpxa_build/libpxa.a" -lcrypto -lmbedcrypto -lm
cc "${cc_flags[@]}" -Wno-error -c "$pxa_system_dir/libpxa/adapters/image/vendor/miniz.c" -o "$build_dir/miniz.o"
cc "${cc_flags[@]}" -DESP_PLATFORM=1 -DCONFIG_LITTLEFS_FCNTL_GET_PATH=0 \
  '-DCONFIG_PXA_STORAGE_PARTITION_LABEL="forbidden-primary"' \
  "${adapter_includes[@]}" -I"$pxa_system_dir/libpxa/adapters/tests" -pthread \
  "$tests_dir/pxa_esp_installations_test.c" "$component_dir/src/package/pxa_esp_installations.c" \
  "$component_dir/src/package/pxa_esp_publisher_directory.c" \
  "$component_dir/src/package/pxa_esp_resource_transfer.c" \
  "$component_dir/src/services/pxa_esp_volumes.c" \
  "$pxa_system_dir/libpxa/adapters/esp/pxa_esp_posix_shim.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_volume.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_installer.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_fs.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_app_store.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_app_home.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_install_record.c" \
  "$pxa_system_dir/libpxa/adapters/openssl/pxa_openssl.c" \
  "$build_dir/miniz.o" "$libpxa_build/libpxa.a" -llz4 -lcrypto -lmbedcrypto -lm -o "$build_dir/installations"
python3 "$tests_dir/test_installations.py" "$build_dir/installations" "$pxa_system_dir"

for migration in app_transfer legacy_adoption; do
adoption_sources=()
if [[ $migration == legacy_adoption ]]; then
  adoption_sources+=("$component_dir/src/package/pxa_esp_legacy_adoption.c"
    "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_storage.c")
fi
cc "${cc_flags[@]}" -DESP_PLATFORM=1 -DCONFIG_LITTLEFS_FCNTL_GET_PATH=0 \
  '-DCONFIG_PXA_STORAGE_PARTITION_LABEL="forbidden-primary"' \
  "${adapter_includes[@]}" -I"$pxa_system_dir/libpxa/adapters/tests" -pthread \
  "$tests_dir/pxa_esp_${migration}_test.c" "${adoption_sources[@]}" "$component_dir/src/package/pxa_esp_installations.c" \
  "$component_dir/src/package/pxa_esp_publisher_directory.c" \
  "$component_dir/src/services/pxa_esp_volumes.c" \
  "$component_dir/src/services/pxa_esp_app_storage.c" \
  "$component_dir/src/services/pxa_esp_image_blockdev.c" \
  "$component_dir/src/services/pxa_esp_private_copy.c" \
  "$component_dir/src/services/pxa_esp_private_authority.c" \
  "$component_dir/src/package/pxa_esp_transfer_receipt.c" \
  "$pxa_system_dir/libpxa/adapters/esp/pxa_esp_posix_shim.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_volume.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_installer.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_fs.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_app_store.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_app_home.c" \
  "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_install_record.c" \
  "$pxa_system_dir/libpxa/adapters/openssl/pxa_openssl.c" \
  "$build_dir/miniz.o" "$libpxa_build/libpxa.a" -llz4 -lcrypto -lmbedcrypto -lm -o "$build_dir/$migration"
python3 "$tests_dir/test_installations.py" "$build_dir/$migration" "$pxa_system_dir"
done

cc "${cc_flags[@]}" "${adapter_includes[@]}" -pthread \
  "$tests_dir/pxa_esp_assets_backend_test.c" "$libpxa_build/libpxa.a" \
  -lmbedcrypto -lm -o "$build_dir/assets_backend"
python3 "$pxa_system_dir/tools/package/test_resource_worker.py" "$build_dir/assets_backend" --music

for backend in surface audio net; do
  backend_sources=()
  if [[ $backend == surface ]]; then
    backend_sources+=("$project_dir/host/esp-idf/components/pxa_render_accel/ppa.c")
  elif [[ $backend == net ]]; then
    backend_sources+=("$component_dir/src/services/pxa_esp_wifi_transfer.c")
  fi
  build_and_run "${backend}_backend" \
    "${adapter_includes[@]}" -pthread \
    "$tests_dir/pxa_esp_${backend}_backend_test.c" \
    "${backend_sources[@]}" "$libpxa_build/libpxa.a" -lm
done

# Constrained-board policy must retain budget charging and release semantics
# while placing large raster assets directly in PSRAM.
build_and_run surface_external_palette \
  -DCONFIG_PXA_RASTER_INTERNAL_ALLOCATION_MAX_BYTES=4096 \
  "${adapter_includes[@]}" -pthread \
  "$tests_dir/pxa_esp_surface_backend_test.c" \
  "$project_dir/host/esp-idf/components/pxa_render_accel/ppa.c" \
  "$libpxa_build/libpxa.a" -lm

# ESP32-P4's optional 128-byte L2 lines must cover the allocation and the
# writeback, including small frames and non-line-aligned final rows.
build_and_run surface_cache128 \
  -DCONFIG_CACHE_L2_CACHE_LINE_SIZE=128 \
  "${adapter_includes[@]}" -pthread \
  "$tests_dir/pxa_esp_surface_backend_test.c" \
  "$project_dir/host/esp-idf/components/pxa_render_accel/ppa.c" \
  "$libpxa_build/libpxa.a" -lm

# Exercise the smallest supported file-handle budget as well as the default.
for fs_handles in 1 8; do
  build_and_run "lazy_storage_$fs_handles" \
    -DCONFIG_PXA_PRIVATE_FS_MAX_OPEN_HANDLES="$fs_handles" \
    -I"$project_dir/host/esp-idf/components/pxa_bluetooth/include" \
    -I"$pxa_system_dir/system/core/include" \
    "${adapter_includes[@]}" -pthread \
    "$tests_dir/pxa_esp_lazy_storage_test.c" \
    "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_fs.c" \
    "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_scheduler_store.c" \
    "$pxa_system_dir/libpxa/adapters/posix/pxa_posix_storage.c" \
    "$libpxa_build/libpxa.a" -lm
done

for affinity in -1 0 1; do
  c++ "${cxx_flags[@]}" -DESP_PLATFORM=1 \
    -DCONFIG_PXA_AUDIO_OUTPUT_TASK_AFFINITY="$affinity" \
    -I"$tests_dir/audio_stubs" -I"$component_dir/include" -I"$component_dir/src/services" \
    -I"$pxa_system_dir/libpxa/include" \
    "$tests_dir/pxa_audio_output_test.cc" "$component_dir/src/services/pxa_codec_memory.cc" \
    "$libpxa_build/libpxa.a" -o "$build_dir/audio_output"
  "$build_dir/audio_output"
done

c++ "${cxx_flags[@]}" -pthread \
  -I"$component_dir/include" -I"$component_dir/src/services" -I"$pxa_system_dir/libpxa/include" \
  "$tests_dir/pxa_codec_memory_test.cc" "$component_dir/src/services/pxa_codec_memory.cc" \
  "$libpxa_build/libpxa.a" -o "$build_dir/codec_memory"
"$build_dir/codec_memory"
python3 "$project_dir/tools/test-audit-codec-memory.py"
python3 "$tests_dir/test_system_font.py"

echo "PXA ESP adapter host tests passed"
