# ps4-usb-net

USB reverse tethering from a jailbroken PS4 (LAN internet) to an unrooted Android phone over ADB (`localabstract:ps4usbnet`).

- `ps4/`: OpenOrbis PS4 homebrew (`libSceUsbd.sprx` + ADB host + IPv4 TCP/UDP NAT relay)
- `android/`: Kotlin `VpnService` client listening on `LocalServerSocket("ps4usbnet")`
- `.github/workflows/build.yml`: Builds both the PS4 `.pkg` and Android `.apk`
