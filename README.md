# bplist-switcher

Recursively finds `Info.plist` files under a given path and sets `ShowInSwitchBoard = true` if it was previously `false`. Targets binary plists only. Does not follow symlinks or modify permissions/ownership.

## Build
```sh
xcrun --sdk iphoneos clang main.c -arch arm64 -mios-version-min=7.0 -o switcher
```

## Fakesign

Before running on a ramdisk, fakesign the binary with [ldid](https://github.com/ProcursusTeam/ldid):
```sh
ldid -S switcher
```

## Usage
```sh
./switcher /path/to/search
```
