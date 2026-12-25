# App-provided sysbuild customization, run by the sysbuild (parent)
# build for each image (auto-included by sysbuild_add_subdirectory
# when app/sysbuild.cmake exists — after all images are added, but
# before any child image configures).
#
# The signing key must reach BOTH images as one consistent value:
#  - the mcuboot image embeds the PUBLIC key (imgtool getpub),
#  - the app image signs with the PRIVATE key (zephyr/cmake/mcuboot.cmake).
# Relative paths break: each image resolves them against a different
# base (app dir vs the MCUboot repo root). Kconfig "$(...)" functions
# are not expanded in the sysbuild Kconfig context (they leak literally
# into build.ninja and break ninja's $-escaping), so sysbuild.conf
# cannot carry an absolute path portably. The key path is computed
# from the script locations instead — same value for both images,
# derived, not hardcoded.
#
# HOW the value is injected matters (this bit us in milestone 1):
# sysbuild's stock glue forwards SB_CONFIG_BOOT_SIGNATURE_KEY_FILE to
# both images by appending CONFIG_*_SIGNATURE_KEY_FILE to each image's
# CONFIG property; that property is written out as the child's
# .config.sysbuild, which the child's Kconfig pass merges LAST —
# beating defconfig, prj.conf, CLI assignments and any earlier
# append. Since we never set that SB_ Kconfig, the stock value is
# MCUboot's default root-rsa-2048.pem, and a set_property() append
# here (running before the glue) LOSES for the app image: mcuboot
# embedded our key while the app was signed with the root dev key →
# KEYHASH mismatch → "Image in the primary slot is not valid!".
#
# The winning move is an IMAGE_CONF_SCRIPT entry appended AFTER the
# stock glue scripts: sysbuild runs the list in order and writes the
# accumulated CONFIG property after the last one, so our entry has the
# final word in .config.sysbuild. (Same trick as Zephyr's own
# tests/boot/test_mcuboot/sysbuild.cmake re-attaching MAIN_image_default.)

set(signing_key_script "${APP_DIR}/sysbuild/signing-key.cmake")

# One-shot WINC1500 firmware updater mode: WINC1500_FW_UPDATER=1 on
# the environment (set by scripts/build.sh --updater) flips the app
# image's Kconfig to CONFIG_APP_WINC1500_FW_UPDATER — main.c is
# replaced by the updater that burns 19.5.2 into the shield's SPI
# flash. Injected as a Kconfig fragment through the image's CONFIG
# property (the same channel the stock glue uses), so it reaches the
# child's .config.sysbuild and beats prj.conf like every sysbuild
# setting must (see the signing key saga above).
if(DEFINED ENV{WINC1500_FW_UPDATER} AND NOT "$ENV{WINC1500_FW_UPDATER}" STREQUAL "")
  set_config_bool(${DEFAULT_IMAGE} CONFIG_APP_WINC1500_FW_UPDATER y)
  # The updater streams thousands of SPI transactions (erase/write/
  # verify of 413 KB). prj.conf's verbose-startup block sets
  # CONFIG_LOG_DEFAULT_LEVEL=4 (DBG) — and spi_ll_stm32 registers its
  # log module WITHOUT an explicit level, so it logs at the DEFAULT
  # level, not at CONFIG_SPI_LOG_LEVEL: silencing SPI_LOG_LEVEL_OFF
  # alone did nothing (the 20261225-204918 run still printed ~29
  # debug lines per SPI transaction, ~125 ms of 115200-baud console
  # each, stretching the burn from ~1 min to hours). The updater's
  # own phase/progress prints are the signal; everything else goes
  # quiet for this mode only. (LOG_DEFAULT_LEVEL is a choice-backed
  # int: setting the int re-points the choice — do NOT also assign
  # the _OFF member, Kconfig rejects undefined-symbol assignments.)
  set_config_int(${DEFAULT_IMAGE} CONFIG_LOG_DEFAULT_LEVEL 0)
  set_config_bool(${DEFAULT_IMAGE} CONFIG_SPI_LOG_LEVEL_OFF y)
  set_config_bool(${DEFAULT_IMAGE} CONFIG_WIFI_LOG_LEVEL_OFF y)
  # No net driver in updater mode: its POST_KERNEL auto-init
  # (winc1500_init → m2m_wifi_init → wait_for_bootrom) hangs FOREVER
  # on a blank WINC flash (TIMEOUT 0xffffffff there) — exactly the
  # state this updater must recover (the 20261225-205812 run hung
  # there, before the boot banner, after the previous run's erase
  # was interrupted mid-way). The updater brings its own BSP shim
  # and selects the ASF HAL directly.
  set_config_bool(${DEFAULT_IMAGE} CONFIG_WIFI_WINC1500 n)
  set_config_bool(${DEFAULT_IMAGE} CONFIG_NETWORKING n)
endif()

get_property(conf_scripts TARGET ${DEFAULT_IMAGE} PROPERTY IMAGE_CONF_SCRIPT)
if(NOT signing_key_script IN_LIST conf_scripts)
  set_property(TARGET ${DEFAULT_IMAGE} APPEND PROPERTY IMAGE_CONF_SCRIPT ${signing_key_script})
endif()

get_property(conf_scripts TARGET mcuboot PROPERTY IMAGE_CONF_SCRIPT)
if(NOT signing_key_script IN_LIST conf_scripts)
  set_property(TARGET mcuboot APPEND PROPERTY IMAGE_CONF_SCRIPT ${signing_key_script})
endif()
