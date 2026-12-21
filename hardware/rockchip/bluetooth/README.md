# Rockchip Bluetooth HAL (RK3588S Fily 8 Pro / AP6275P)

The AP6275P (Broadcom BCM43752) exposes its Bluetooth controller on UART9.
The stock Android 12 BSP configures it in `bt_vendor.conf`:

```
UartPort = /dev/ttyS9
FwPatchFilePath = /vendor/etc/firmware/
```

On the mainline kernel the board DTS (`&uart9` `bluetooth` node, compatible
`brcm,bcm43438-bt`) binds UART9 to the `hci_uart_bcm` serdev driver, which
creates the `hci0` controller and loads the Broadcom patchram itself.  The
UART is owned by the kernel, so `/dev/ttyS9` is not exposed; the AIDL HAL
therefore uses the kernel HCI user channel (`HCI_CHANNEL_USER` on `hci0`)
through `NetBluetoothMgmt::openHci()`.  The product still sets
`vendor.ser.bt-uart=/dev/ttyS9` so the HAL's serial fallback matches the
stock BSP if the serdev node is ever disabled.

## Firmware

`device/rockchip/rk3588/firmware/brcm/BCM4362A2.hcd` is the stock BSP patchram
for this module (the file name comes from the controller's BT subversion; its
embedded version string is `BCM43752A2 UART 37.4MHz Ampak AP6275P sLNA iLNA
[Version: 0036.0052]`).  `hci_bcm` requests `brcm/BCM4362A2.hcd` during probe
(`Bluetooth: hci0: BCM: chip id 159`, `BCM4362A2 (000.017.017)`), before
`/vendor` is mounted, so it is built into the kernel through
`CONFIG_EXTRA_FIRMWARE` in
`device/rockchip/rk3588/kernel/rk3588s-fily-8pro.config`; a copy in
`/vendor/etc/firmware/brcm/` is kept as a fallback.

## Service

`aidl/` contains AOSP's reference `IBluetoothHci` implementation from
`hardware/interfaces/bluetooth/aidl/default`, built as
`android.hardware.bluetooth-service.rockchip` and installed to
`/vendor/bin/hw/`.  It registers `android.hardware.bluetooth.IBluetoothHci/default`
and declares it in a VINTF fragment, which is what the Bluetooth stack checks
before starting.
