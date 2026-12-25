# App-provided sysbuild customization, run by the sysbuild (parent)
# build for each image (auto-included by sysbuild_add_subdirectory
# when app/sysbuild.cmake exists — before the images configure).
#
# The signing key must reach BOTH images as one consistent value:
#  - the mcuboot image embeds the PUBLIC key (imgtool getpub),
#  - the app image signs with the PRIVATE key (cmake/mcuboot.cmake).
# Relative paths break: each image resolves them against a different
# base (app dir vs the MCUboot repo root). Kconfig "$(...)" functions
# are not expanded in the sysbuild Kconfig context (they leak literally
# into build.ninja and break ninja's $-escaping), so sysbuild.conf
# cannot carry an absolute path portably. This script computes it from
# APP_DIR instead — same value for both images, derived, not hardcoded.

set(signing_key "${APP_DIR}/../keys/dev.pem")

set_property(TARGET mcuboot APPEND_STRING PROPERTY CONFIG
             "CONFIG_BOOT_SIGNATURE_KEY_FILE=\"${signing_key}\"\n")

set_property(TARGET ${DEFAULT_IMAGE} APPEND_STRING PROPERTY CONFIG
             "CONFIG_MCUBOOT_SIGNATURE_KEY_FILE=\"${signing_key}\"\n")
