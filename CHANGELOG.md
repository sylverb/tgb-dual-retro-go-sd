# Changelog

## [v1.0.1]

### Added

- Nothing.

### Changed

- Nothing.

### Fixed

- SRAM saving works again (`SaveSram` path check always succeeded, so saves
  were never written).
- MBC5 cart RAM starts disabled and follows the RAM-enable register, so games
  such as Mole Mania DX no longer overwrite SRAM loaded from the save file.

### Install

**Core**

- Download `tgbdual-vx.x.x.zip` from the GitHub release and unzip it onto the
  SD card root (it places `cores/tgbdual.bin`).
- Put ROMs under `/roms/gb/` (`.gb`) and `/roms/gbc/` (`.gbc`).
- Optional boot ROMs: `/bios/gb/gb_bios.bin`, `/bios/gb/gbc_bios.bin`.
- Optional cheats: `.ggcodes` in /cheats/gb or /cheats/gbc.
- Requires firmware whose ABI matches `SDK_VERSION` in this repository.
