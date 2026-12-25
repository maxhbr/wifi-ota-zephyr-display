# Runs as an IMAGE_CONF_SCRIPT (registered from app/sysbuild.cmake)
# for both images, AFTER the stock sysbuild glue
# (ALL_image_default.cmake, MAIN_image_default.cmake /
# BOOTLOADER_image_default.cmake).
#
# Why after: sysbuild's own glue forwards
# SB_CONFIG_BOOT_SIGNATURE_KEY_FILE to each image by appending
# CONFIG_<...>_SIGNATURE_KEY_FILE to the image's CONFIG property, and
# the property is written out as .config.sysbuild, which the child
# image's Kconfig pass merges LAST (as FORCED_CONF_FILE) — beating
# every other fragment including CLI assignments. Since we never set
# that SB_ Kconfig, the stock value is MCUboot's default
# root-rsa-2048.pem, and any earlier append loses. The last script in
# IMAGE_CONF_SCRIPT appends last, so this file has the final word.
#
# Both lines must name the SAME key file:
#  - mcuboot embeds the public key (autogen-pubkey.c via imgtool getpub),
#  - the app image signs with the private key (zephyr/cmake/mcuboot.cmake).
# A mismatch boots to "Image in the primary slot is not valid!".
#
# CMAKE_CURRENT_LIST_DIR is this file's dir (app/sysbuild), so the key
# path does not depend on which app dir sysbuild was invoked with.

set(signing_key "${CMAKE_CURRENT_LIST_DIR}/../../keys/dev.pem")

if(NOT EXISTS "${signing_key}")
  message(FATAL_ERROR
          "MCUboot signing key not found: ${signing_key}\n"
          "Generate it once with: scripts/gen-keys.sh (just keys)")
endif()

if(ZCMAKE_APPLICATION STREQUAL "mcuboot")
  # Bootloader image: embed the PUBLIC key for validation.
  set_config_string(${ZCMAKE_APPLICATION} CONFIG_BOOT_SIGNATURE_KEY_FILE "${signing_key}")
else()
  # Application image: sign with the PRIVATE key.
  set_config_string(${ZCMAKE_APPLICATION} CONFIG_MCUBOOT_SIGNATURE_KEY_FILE "${signing_key}")
endif()
