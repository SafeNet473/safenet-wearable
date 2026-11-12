# Flashed through the SOICbite (JP1) from the nRF52840 DK's P20 header. That link
# gives bit errors above a few hundred kHz, so keep SWD slow.
# Never full-erase: UICR holds REGOUT0 = 2.7 V and the u-blox BLE MAC.
board_runner_args(jlink "--device=nRF52840_xxAA" "--speed=100")
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
