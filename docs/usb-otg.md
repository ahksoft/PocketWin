# USB OTG Passthrough

This document describes the USB device passthrough implementation that allows Windows programs to use USB devices plugged into the Android phone via OTG.

## Architecture

The implementation uses the USB/IP protocol (mode 1), which is simpler than WinDroid's shared-memory ring mode (mode 2).

### Mode 1: USB/IP (Current Implementation)

```
[USB Device] → OTG Port → Android USB Host → UsbManager
       ↓
UsbBridge.java (Java) → usbipd.c (Native) → TCP Server (127.0.0.1:3240)
       ↓
Windows (via USB/IP) → usbip-win2 client → 10.0.2.2:3240 → USB Device
```

### Components

| Component | Location | Description |
|-----------|----------|-------------|
| `UsbBridge.java` | `app/src/com/pocketnt/app/` | Java wrapper for USB device enumeration, permission handling, and JNI calls |
| `usbipd.c` | `app/src/main/cpp/` | Native USB/IP server using Android's usbfs interface |
| `build_usbip.sh` | `scripts/` | Build script for native library using NDK |

### How It Works

1. **Device Detection**: When a USB device is plugged into the phone's OTG port, Android broadcasts `ACTION_USB_DEVICE_ATTACHED`. `UsbBridge` receives this and offers the device for permission.

2. **Permission**: Android prompts the user to grant "Always allow from this computer" for the device. Upon granting, `UsbBridge.attachDevice()` opens the device and claims all its interfaces via `UsbDeviceConnection.claimInterface()`.

3. **USB/IP Registration**: The device's file descriptor is passed to the native USB/IP server via `nativeUsbipAdd()`. The server adds the device to its internal table.

4. **Windows Connection**: Windows (inside the VM) runs `usbip-win2`'s client:
   ```cmd
   usbip.exe attach -r 10.0.2.2 -b <busid>
   ```
   The guest VM reaches the phone's USB/IP server at `10.0.2.2:3240` (via NAT through GuestNet).

5. **Data Transfer**: USB requests from Windows are translated by usbip-win2 into USB/IP packets, which the phone's server receives, translates to usbfs URBs, and executes on the Android USB host.

### Limitations

- **Input devices**: Keyboards, mice, and game controllers stay with Android (they work via the existing touch/keyboard/gamepad input paths).
- **Mass Storage**: USB mass storage devices (like thumb drives) should work after attachment.
- **Audio**: USB audio interfaces are supported via the audio path.
- **Webcams**: UVC devices may work for video capture.
- **DisplayLink docks**: Supported for ethernet, audio, and USB ports on the dock.

## Future: Mode 2 (Ring Mode)

Mode 2 uses shared memory for lower latency and is planned for future implementation:

- Requires `hwusb.sys` kernel driver in Windows
- Uses shared-memory submit/completion rings
- Would need integration with the kernel's NT subsystem

## Building

```bash
./scripts/build_apk.sh
```

The USB/IP native library is built as `libpocketusbip.so` (arm64-v8a).

## Testing

1. Plug a USB device into the phone's OTG port.
2. Grant permission when prompted.
3. On Windows, run:
   ```cmd
   usbip.exe list -r 10.0.2.2
   usbip.exe attach -r 10.0.2.2 -b <busid-from-list>
   ```
4. Check Device Manager for the attached device.