# Wearable hardware

The custom wearable PCB and its 3D-printed enclosure.

![Top and bottom render](pcb_render.jpg)

## PCB

4-layer, 29 x 24 mm, assembled by JLCPCB (ordered 2026-11-02). Main parts: u-blox
BMD-340 (nRF52840) module, LSM6DSOX IMU, LPS28DFW barometer, AT42QT1011 capacitive
wear sensor, ICS-43434 I2S microphone, MAX98357A amplifier, BQ25185 charger, USB-C.

| Folder | What it is |
|---|---|
| `altium/` | The original Altium Designer project: `SafeNet_Wearable.PrjPcb`, schematics `MCU_Power.SchDoc` and `Components.SchDoc`, layout `PCB.PcbDoc`. These are the source files. |
| `kicad/` | A KiCad copy imported from the Altium layout, so the board opens in free software. Most 3D models are embedded; `3d/` holds the barometer's. Edit the Altium files, not this. |
| `pcb_render.jpg` | Top and bottom render from the KiCad copy. |

The firmware's board definition for this PCB is `boards/` (board `safenet_wearable`).

## Enclosure

| File | What it is |
|---|---|
| `enclosure/build_case.FCMacro` | FreeCAD macro that builds the case, lid and button caps from a table of dimensions. This is the final "tall" case (walls 10 mm taller than the first fit, `extra_h`). |
| `enclosure/*.stl` | The case, lid and the SOS (red) and cancel (green) button caps it produced. Printed in PLA on a Bambu A1 mini with a 0.4 mm nozzle. |
