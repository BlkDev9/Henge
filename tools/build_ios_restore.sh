#!/bin/zsh
# Builds the installer's libraries for iOS arm64 into build/ios/libhengerestore.a:
# libplist, libimobiledevice-glue, libusbmuxd, libimobiledevice, libtatsu,
# libirecovery, usbmuxd, idevicerestore (all third_party, vendored sources),
# mbedtls (only so libimobiledevice compiles: a restore never opens TLS),
# libzip, and HengeVM's libusb stand-in, curl stand-in and install
# driver. The Mac build (make) uses Homebrew's copies of the same libraries.
set -e
# "tools/build_ios_restore.sh mac" builds the very same sources for the Mac into
# build/mac-restore, so tests on the Mac run the restore code iOS ships.
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TP="$ROOT/third_party"
if [ "$1" = mac ]; then
    BUILD="$ROOT/build/mac-restore"
    SDKNAME=macosx
    CC=(xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0)
    COMPAT=() # the Mac SDK still has NSURLHandle.h
else
    BUILD="$ROOT/build/ios"
    SDKNAME=iphoneos
    CC=(xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=17.0)
    # iOS SDK 27.1's Foundation/NSURL.h imports <Foundation/NSURLHandle.h> but no longer ships it
    # (the empty stand-in is in ios/compat/include).
    COMPAT=(-I"$ROOT/ios/compat/include")
fi
OUT="$BUILD/restore"
SDK="$(xcrun --sdk $SDKNAME --show-sdk-path)"
CC+=(-isysroot "$SDK")
mkdir -p "$OUT"
COMMON=(-O2 -w -DHAVE_CONFIG_H -I"$TP/restore_config" -I"$TP" -I"$TP/libusb-1.0" -I"$TP/curl_include"
        -I"$TP/libplist/include" -I"$TP/libimobiledevice-glue/include" -I"$TP/libusbmuxd/include"
        -I"$TP/libimobiledevice/include" -I"$TP/libimobiledevice" -I"$TP/libtatsu/include" -I"$TP/libirecovery/include"
        -I"$TP/libzip/lib" -I"$TP/restore_config/libzip" -I"$TP/mbedtls/include")
OBJS=()

compile() { # name extra-flags... -- files...
    local name=$1; shift
    local flags=()
    while [ "$1" != "--" ]; do flags+=("$1"); shift; done
    shift
    mkdir -p "$OUT/$name"
    for f in "$@"; do
        local o="$OUT/$name/$(basename "${f%.*}").o"
        if [ ! -f "$o" ] || [ "$f" -nt "$o" ]; then
            "${CC[@]}" "${LEAD[@]}" "${COMMON[@]}" -I"${f:h}" "${flags[@]}" -c "$f" -o "$o" || { echo "FAILED: $f" >&2; return 1; }
        fi
        OBJS+=("$o")
    done
}

# libzip: its platform config is committed (third_party/restore_config/libzip), so
# it compiles with the same clang call as everything else and needs no cmake.
LZ=(
    siphash.c zip_add.c zip_add_dir.c zip_add_entry.c zip_algorithm_deflate.c zip_buffer.c
    zip_close.c zip_crypto.c zip_delete.c zip_dir_add.c zip_dirent.c zip_discard.c zip_entry.c
    zip_error.c zip_error_clear.c zip_error_get.c zip_error_get_sys_type.c zip_error_strerror.c
    zip_error_to_str.c zip_extra_field.c zip_extra_field_api.c zip_fclose.c zip_fdopen.c
    zip_file_add.c zip_file_error_clear.c zip_file_error_get.c zip_file_get_comment.c
    zip_file_get_external_attributes.c zip_file_get_offset.c zip_file_rename.c zip_file_replace.c
    zip_file_set_comment.c zip_file_set_encryption.c zip_file_set_external_attributes.c
    zip_file_set_mtime.c zip_file_strerror.c zip_fopen.c zip_fopen_encrypted.c zip_fopen_index.c
    zip_fopen_index_encrypted.c zip_fread.c zip_fseek.c zip_ftell.c zip_get_archive_comment.c
    zip_get_archive_flag.c zip_get_encryption_implementation.c zip_get_file_comment.c zip_get_name.c
    zip_get_num_entries.c zip_get_num_files.c zip_hash.c zip_io_util.c zip_libzip_version.c
    zip_memdup.c zip_name_locate.c zip_new.c zip_open.c zip_pkware.c zip_progress.c zip_realloc.c
    zip_rename.c zip_replace.c zip_set_archive_comment.c zip_set_archive_flag.c
    zip_set_default_password.c zip_set_file_comment.c zip_set_file_compression.c zip_set_name.c
    zip_source_accept_empty.c zip_source_at_eof.c zip_source_begin_write.c
    zip_source_begin_write_cloning.c zip_source_buffer.c zip_source_call.c zip_source_close.c
    zip_source_commit_write.c zip_source_compress.c zip_source_crc.c zip_source_error.c
    zip_source_file_common.c zip_source_file_stdio.c zip_source_file_stdio_named.c
    zip_source_free.c zip_source_function.c zip_source_get_dostime.c
    zip_source_get_file_attributes.c zip_source_is_deleted.c zip_source_layered.c
    zip_source_open.c zip_source_pass_to_lower_layer.c zip_source_pkware_decode.c
    zip_source_pkware_encode.c zip_source_read.c zip_source_remove.c zip_source_rollback_write.c
    zip_source_seek.c zip_source_seek_write.c zip_source_stat.c zip_source_supports.c
    zip_source_tell.c zip_source_tell_write.c zip_source_window.c zip_source_write.c
    zip_source_zip.c zip_source_zip_new.c zip_stat.c zip_stat_index.c zip_stat_init.c
    zip_strerror.c zip_string.c zip_unchange.c zip_unchange_all.c zip_unchange_archive.c
    zip_unchange_data.c zip_utf-8.c zip_random_unix.c
)
LEAD=(-I"$TP/libzip/lib" -I"$TP/restore_config/libzip")
LIBZIP_SRC=()
for f in "${LZ[@]}"; do LIBZIP_SRC+=("$TP/libzip/lib/$f"); done
compile libzip -- "${LIBZIP_SRC[@]}" "$TP/restore_config/libzip/zip_err_str.c"
LEAD=()

compile mbedtls -I"$TP/mbedtls/library" -- "$TP"/mbedtls/library/*.c
compile plist -I"$TP/libplist/libcnary/include" -DPACKAGE_VERSION='"2.8.0-henge"' -- \
    "$TP"/libplist/src/*.c "$TP"/libplist/libcnary/*.c
compile glue -DPACKAGE_VERSION='"1.3.3-henge"' -- "$TP"/libimobiledevice-glue/src/*.c
compile usbmuxdc -DPACKAGE_VERSION='"2.1.1-henge"' -DPACKAGE_STRING='"libusbmuxd"' -- "$TP"/libusbmuxd/src/*.c
compile imd -DHAVE_MBEDTLS -DPACKAGE_VERSION='"1.4.0-henge"' -DPACKAGE_STRING='"libimobiledevice"' \
    -I"$TP/libimobiledevice/src" -I"$TP/libimobiledevice/common" -- \
    "$TP"/libimobiledevice/src/*.c "$TP"/libimobiledevice/common/*.c
compile tatsu -DPACKAGE_VERSION='"1.0.5-henge"' -- "$TP"/libtatsu/src/*.c
compile irecv -DPACKAGE_VERSION='"1.3.1-henge"' -- "$TP"/libirecovery/src/libirecovery.c
compile muxd -DPACKAGE_NAME='"usbmuxd"' -DPACKAGE_VERSION='"1.1.1-henge"' -Dmain=usbmuxd_main -Dlog_level=usbmuxd_log_level -- \
    "$TP"/usbmuxd/src/*.c
compile idr -I"$TP/idevicerestore/src" -DIDEVICERESTORE_NOMAIN -DPACKAGE_NAME='"idevicerestore"' -DPACKAGE_VERSION='"1.0.0-henge"' -- \
    "$TP"/idevicerestore/src/*.c
compile henge -std=c11 -I"$ROOT/core" -I"$ROOT/host" -I"$ROOT/devices" -- \
    "$ROOT/host/libusb_shim.c" "$ROOT/host/install.c"
compile hengeobjc -fobjc-arc "${COMPAT[@]}" -- "$ROOT/host/curl_shim.m"

rm -f "$BUILD/libhengerestore.a"
xcrun --sdk $SDKNAME libtool -static -no_warning_for_no_symbols -o "$BUILD/libhengerestore.a" \
    "${OBJS[@]}" 2>&1 | grep -v 'same member name' || true
ls -la "$BUILD/libhengerestore.a"
