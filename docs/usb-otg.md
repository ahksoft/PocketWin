# USB OTG Passthrough

This document describes the USB device passthrough implementation that allows Windows programs to use USB devices plugged into the Android phone via OTG.

## Architecture

Two modes are implemented:

### Mode 1: USB/IP (Current Implementation)

```
[USB Device] → OTG Port → Android USB Host → UsbManager
      ↓
UsbBridge.java (Java) → usbipd.c (Native) → TCP Server (127.0.0.1:3240)
      ↓
Windows (via USB/IP) → usbip-win2 client → 10.0.2.2:3240 → USB Device
```

### Mode 2: Ring Mode (Shared Memory)

```
[USB Device] → OTG Port → Android USB Host → UsbManager
      ↓
UsbBridge.java (Java) → usb_host.c (Native) → Shared Memory Region (64 MiB)
      ↓
Windows (via hwusb.sys) → Submit/Completion Rings → USB Device
```

### Components

| Component | Location | Description |
|-----------|----------|-------------|
| `UsbBridge.java` | `app/src/com/pocketnt/app/` | Java wrapper for USB device enumeration, permission handling, and JNI calls |
| `usbipd.c` | `app/src/main/cpp/` | Native USB/IP server using Android's usbfs interface (Mode 1) |
| `usb_host.c` | `app/src/main/cpp/` | Native ring mode backend using usbfs ioctls (Mode 2) |
| `usb_engine.c/h` | `app/src/main/cpp/` | Ring engine: submit/completion ring management (Mode 2) |
| `hw_usb.h` | `app/src/main/cpp/` | Ring layout structures and constants (Mode 2) |
| `build_usbip.sh` | `scripts/` | Build script for native library using NDK |

### Mode 1: USB/IP - How It Works

1. **Device Detection**: When a USB device is plugged into the phone's OTG port, Android broadcasts `ACTION_USB_DEVICE_ATTACHED`. `UsbBridge` receives this and offers the device for permission.

2. **Permission**: Android prompts the user to grant "Always allow from this computer" for the device. Upon granting, `UsbBridge.attachDevice()` opens the device and claims all its interfaces via `UsbDeviceConnection.claimInterface()`.

3. **USB/IP Registration**: The device's file descriptor is passed to the native USB/IP server via `nativeUsbipAdd()`. The server adds the device to its internal table.

4. **Windows Connection**: Windows (inside the VM) runs `usbip-win2`'s client:
   ```cmd
   usbip.exe attach -r 10.0.2.2 -b <busid>
   ```
   The guest VM reaches the phone's USB/IP server at `10.0.2.2:3240` (via NAT through GuestNet).

5. **Data Transfer**: USB requests from Windows are translated by usbip-win2 into USB/IP packets, which the phone's server receives, translates to usbfs URBs, and executes on the Android USB host.

### Mode 2: Ring Mode - How It Works

1. **Device Detection & Permission**: Same as Mode 1 - uses Android's UsbManager for enumeration and permission.

2. **Shared Memory Setup**: The Java side allocates a 64 MiB `ByteBuffer` (direct, page-aligned) and passes it to `nativeStart(region)`. The native side initializes the region with `usb_region_init()`.

3. **Device Registration**: When a device is attached, `nativeRingAttach()` is called with the usbfs file descriptor. It:
   - Allocates a `struct dev` with the `usb_engine`
   - Offers the device in the global device table via `usb_table_offer()`
   - Spawns a worker thread that runs `usb_engine_poll()` in a loop

4. **Ring Communication**:
   - **Guest (Windows hwusb.sys)** pushes requests to the submit ring (`sub_head`)
   - **Host (Android)** pops from submit ring, submits URBs via `ioctl(fd, USBDEVFS_SUBMITURB)`, and reaps completions with `USBDEVFS_REAPURBNDELAY`
   - **Host** pushes completions to the completion ring (`cmp_head`)
   - **Guest** pops completions from completion ring (`cmp_tail`)
   - Indices use atomic acquire/release semantics; data payloads live in the per-device arena

5. **Windows Side**: Requires `hwusb.sys` (KMDF/UdeCx virtual host controller driver) which maps the shared memory region and presents the USB devices to Windows.

### Limitations

- **Input devices**: Keyboards, mice, and game controllers stay with Android (they work via the existing touch/keyboard/gamepad input paths).
- **Mass Storage**: USB mass storage devices (like thumb drives) should work after attachment.
- **Audio**: USB audio interfaces are supported via the audio path.
- **Webcams**: UVC devices may work for video capture.
- **DisplayLink docks**: Supported for ethernet, audio, and USB ports on the dock.

## Building

```bash
./scripts/build_apk.sh
```

The USB/IP native library is built as `libpocketusbip.so` (arm64-v8a). Ring mode components are compiled into the same library.

## Testing

### Mode 1 (USB/IP):

1. Plug a USB device into the phone's OTG port.
2. Grant permission when prompted.
3. On Windows, run:
   ```cmd
   usbip.exe list -r 10.0.2.2
   usbip.exe attach -r 10.0.2.2 -b <busid-from-list>
   ```
4. Check Device Manager for the attached device.

### Mode 2 (Ring Mode):

1. Set ring mode: `am broadcast -a dev.pocketnt.app.USB_MODE --es mode ring`
2. Plug a USB device into the phone's OTG port.
3. Grant permission when prompted.
4. Windows must have `hwusb.sys` driver installed and running.
5. Device appears automatically in Windows Device Manager.