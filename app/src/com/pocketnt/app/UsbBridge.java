package com.pocketnt.app;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbManager;
import android.util.Log;

import java.nio.ByteBuffer;

/**
 * USB/IP passthrough bridge (usb/README.md): enumerates USB devices, requests permission,
 * opens and claims them, and hands the usbfs file descriptor to native code for USB/IP serving.
 * Windows (via usbip-win2) connects to 10.0.2.2:3240 and imports devices with "usbip.exe attach".
 *
 * Usage:
 *   UsbBridge.start(context, regionBuffer);  // Initialize with shared memory region
 *   // Android asks for permission when devices are plugged in; when granted, native code handles the rest.
 *   UsbBridge.stop();
 *
 * USB mode: "usbip" (default) or "ring" (uses shared memory region, like WinDroid's mode 2).
 *   am broadcast -a dev.pocketnt.app.USB_MODE --es mode ring
 */
public class UsbBridge {
    static {
        System.loadLibrary("pocketusbip");
    }

    private static final String TAG = "PocketNT-USB";
    public static final int USBIP_PORT = 3240;   // 127.0.0.1 only; guest reaches it as 10.0.2.2 (via NAT)

    private static final String ACTION_PERMISSION = "com.pocketnt.app.USB_PERMISSION";
    private static final String ACTION_MODE = "com.pocketnt.app.USB_MODE";
    private static final String ACTION_DUMP = "com.pocketnt.app.USB_DUMP";

    private final Context ctx;
    private final UsbManager usbManager;
    private final Object openDevicesLock = new Object();
    // Device name -> OpenDevice info (fd, connection, slot, usbip)
    private final java.util.HashMap<String, OpenDevice> openDevices = new java.util.HashMap<>();
    private volatile boolean enabled = true;
    private volatile boolean usbipMode = true;
    private BroadcastReceiver receiver;
    private ByteBuffer regionBuffer;

    private static class OpenDevice {
        final UsbDevice device;
        final UsbDeviceConnection connection;
        final int slot;
        final long ringHandle;  // For ring mode
        OpenDevice(UsbDevice d, UsbDeviceConnection c, int s) {
            this.device = d; this.connection = c; this.slot = s; this.ringHandle = 0;
        }
        OpenDevice(UsbDevice d, UsbDeviceConnection c, int s, long h) {
            this.device = d; this.connection = c; this.slot = s; this.ringHandle = h;
        }
    }

    public UsbBridge(Context context) {
        this.ctx = context.getApplicationContext();
        this.usbManager = (UsbManager) ctx.getSystemService(Context.USB_SERVICE);
    }

    /**
     * Initialize the USB/IP server with the shared memory region.
     * The region buffer is used for "ring" mode if enabled.
     */
    public void start(ByteBuffer region) {
        stop();
        this.regionBuffer = region;

        // Start USB/IP server
        if (usbipMode) {
            int result = nativeUsbipStart(USBIP_PORT);
            Log.i(TAG, "USB/IP server started on port " + USBIP_PORT + " (result=" + result + ")");
        }

        // Register broadcast receiver for USB events
        IntentFilter filter = new IntentFilter();
        filter.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        filter.addAction(ACTION_PERMISSION);
        filter.addAction(ACTION_MODE);
        filter.addAction(ACTION_DUMP);
        ctx.registerReceiver(receiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context c, Intent i) {
                UsbDevice dev = i.getParcelableExtra(UsbManager.EXTRA_DEVICE);
                if (dev == null) return;

                switch (i.getAction()) {
                    case UsbManager.ACTION_USB_DEVICE_ATTACHED:
                        offerDevice(dev);
                        break;
                    case UsbManager.ACTION_USB_DEVICE_DETACHED:
                        releaseDevice(dev);
                        break;
                    case ACTION_PERMISSION:
                        UsbDevice granted = i.getParcelableExtra(UsbManager.EXTRA_DEVICE);
                        if (i.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                            attachDevice(granted);
                        } else {
                            Log.i(TAG, "Permission denied for device " + granted);
                        }
                        break;
                    case ACTION_MODE:
                        String mode = i.getStringExtra("mode");
                        if ("ring".equals(mode)) {
                            setRingMode(true);
                        } else {
                            setRingMode(false);
                        }
                        break;
                    case ACTION_DUMP:
                        int offset = i.getIntExtra("offset", 0);
                        if (regionBuffer != null) {
                            StringBuilder sb = new StringBuilder();
                            for (int j = 0; j < 48 && offset + j < regionBuffer.capacity(); j++) {
                                sb.append(String.format("%02x", regionBuffer.get(offset + j) & 0xFF));
                            }
                            Log.i(TAG, "region dump: " + sb.toString());
                        }
                        break;
                }
            }
        }, filter, Context.RECEIVER_EXPORTED);

        // Offer already-connected devices
        synchronized (openDevicesLock) {
            for (UsbDevice dev : usbManager.getDeviceList().values()) {
                offerDevice(dev);
            }
        }

        enabled = true;
        Log.i(TAG, "USB bridge started, mode=" + (usbipMode ? "usbip" : "ring"));
    }

    /**
     * Stop the USB bridge and release all devices.
     */
    public void stop() {
        if (receiver != null) {
            try { ctx.unregisterReceiver(receiver); } catch (IllegalArgumentException ignored) {}
            receiver = null;
        }
        synchronized (openDevicesLock) {
            for (OpenDevice od : openDevices.values()) {
                try { od.connection.releaseInterface(od.device.getInterface(0)); } catch (Exception ignored) {}
                od.connection.close();
            }
            openDevices.clear();
        }
        nativeCleanup();
        Log.i(TAG, "USB bridge stopped");
    }

    /**
     * Check if a device passes through (vs. staying with Android).
     * Input devices and hubs stay with Android so the desktop can receive keyboard/mouse.
     */
    private boolean passesFilter(UsbDevice d) {
        // Hubs stay with Android
        if (d.getInterfaceCount() > 0 && d.getInterface(0).getInterfaceClass() == UsbConstants.USB_CLASS_HUB) {
            return false;
        }
        // HID devices (keyboards, mice, gamepads) stay with Android
        for (int i = 0; i < d.getInterfaceCount(); i++) {
            if (d.getInterface(i).getInterfaceClass() == UsbConstants.USB_CLASS_HID) {
                return false;
            }
        }
        return true;
    }

    private void offerDevice(UsbDevice d) {
        if (!enabled || !passesFilter(d) || openDevices.containsKey(d.getDeviceName())) return;

        if (usbManager.hasPermission(d)) {
            attachDevice(d);
        } else {
            Intent permIntent = new Intent(ACTION_PERMISSION);
            permIntent.setPackage(ctx.getPackageName());
            PendingIntent pi = PendingIntent.getBroadcast(ctx, d.getDeviceId(), permIntent,
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE);
            usbManager.requestPermission(d, pi);
        }
    }

    private void attachDevice(UsbDevice d) {
        if (openDevices.containsKey(d.getDeviceName())) return;

        UsbDeviceConnection conn = usbManager.openDevice(d);
        if (conn == null) {
            Log.w(TAG, "Cannot open device " + d);
            return;
        }

        // Claim all interfaces (takes device from Android's drivers)
        for (int i = 0; i < d.getInterfaceCount(); i++) {
            if (!conn.claimInterface(d.getInterface(i), true)) {
                Log.w(TAG, "Cannot claim interface " + i + " for device " + d);
                conn.close();
                return;
            }
        }

        // Get raw descriptors
        byte[] rawDesc = conn.getRawDescriptors();
        // Parse busnum and devnum from device name (/dev/bus/usb/B/D)
        String devName = d.getDeviceName();
        int busnum = 1, devnum = d.getDeviceId();
        if (devName != null && devName.startsWith("/dev/bus/usb/")) {
            String[] parts = devName.split("/");
            if (parts.length >= 5) {
                busnum = Integer.parseInt(parts[3]);
                devnum = Integer.parseInt(parts[4]);
            }
        }

        int slot;
        if (usbipMode) {
            // USB/IP mode: add to the USB/IP server
            slot = nativeUsbipAdd(conn.getFileDescriptor(), busnum, devnum,
                    d.getVendorId(), d.getProductId(), rawDesc);
            if (slot >= 0) {
                // Tell Windows to attach via usbip-win2 (if guestAgent is available)
                try {
                    java.lang.reflect.Method m = Kernel.class.getDeclaredMethod("guestAgentAttachUsb", String.class);
                    m.invoke(null, String.format("%d-%d", busnum, devnum));
                } catch (Exception ignored) {
                    // guestAgent not available, user must run usbip.exe attach manually
                }
            }
        } else {
            // Ring mode: add via native USB engine
            // This requires a shared memory region initialized by nativeStart(regionBuffer)
            long handle = nativeRingAttach(conn.getFileDescriptor(), busnum, devnum,
                    d.getVendorId(), d.getProductId(), 3, rawDesc);
            if (handle == 0) {
                Log.w(TAG, "Ring attach failed for device " + d);
                conn.close();
                return;
            }
            slot = 0; // slot is managed by native side
            openDevices.put(d.getDeviceName(), new OpenDevice(d, conn, slot, handle));
        }
        Log.i(TAG, "Device " + d + " attached in slot " + slot);
    }

    private void releaseDevice(UsbDevice d) {
        synchronized (openDevicesLock) {
            OpenDevice od = openDevices.remove(d.getDeviceName());
            if (od == null) return;

            if (usbipMode) {
                nativeUsbipRemove(od.slot);
            } else {
                nativeRingDetach(od.ringHandle);
            }
            // Release and close
            for (int i = 0; i < d.getInterfaceCount(); i++) {
                try { od.connection.releaseInterface(d.getInterface(i)); } catch (Exception ignored) {}
            }
            od.connection.close();
            Log.i(TAG, "Device " + d + " released");
        }
    }

    public boolean isEnabled() { return enabled; }
    public void setEnabled(boolean on) { enabled = on; }

    public boolean isUsbipMode() { return usbipMode; }
    public void setRingMode(boolean ring) {
        usbipMode = !ring;
        Log.i(TAG, "USB mode changed to " + (usbipMode ? "usbip" : "ring"));
    }

    // JNI native methods
    private static native void nativeStart(ByteBuffer region);
    private static native int nativeUsbipStart(int port);
    private static native int nativeUsbipAdd(int fd, int busnum, int devnum, int vid, int pid, byte[] desc);
    private static native void nativeUsbipRemove(int slot);
    private static native void nativeCleanup();
    private static native int nativeSlotState(int slot);
    // Ring mode
    private static native long nativeRingAttach(int fd, int busnum, int devnum, int vid, int pid, int speed, byte[] desc);
    private static native void nativeRingDetach(long handle);
}