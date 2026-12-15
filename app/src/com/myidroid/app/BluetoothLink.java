// SPDX-License-Identifier: GPL-3.0-or-later

package com.myidroid.app;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The client end of ikernel's Bluetooth bridge (kernel/hostlink.h, kernel/bluetooth.h).
 * iDroid has no Bluetooth chip: the guest's bluetoothd stays up but idle (it sees a virtual
 * machine), and Android keeps the radio. This link mirrors Android's adapter state and its
 * bonded/connected device list into the guest, and hands guest requests back to Android to
 * perform with the public BluetoothDevice API. All of it is ordinary, non-root app code.
 *
 * The wire format is fixed-size and little-endian. Android to ikernel is a 16-byte header
 * ('IDBL', flags, count, reserved) then up to 16 device records (6-byte address, 32-byte
 * UTF-8 name, class, type, flags, rssi). ikernel to Android is a 16-byte request ('IDBR',
 * op, address, reserved). Fields mirror kernel/bluetooth.h exactly.
 */
final class BluetoothLink {
    private static final String TAG = "iDroid";

    private static final int REPORT_MAGIC = 0x4c424449;   // 'IDBL'
    private static final int REQUEST_MAGIC = 0x52424449;  // 'IDBR'
    private static final int MAX_DEVICES = 16;
    private static final int NAME_LEN = 32;
    private static final int DEVICE_SIZE = 6 + NAME_LEN + 4 + 4 + 4 + 4;  // 54
    private static final int REPORT_SIZE = 16 + MAX_DEVICES * DEVICE_SIZE;  // 880

    private static final int OP_CONNECT = 1, OP_DISCONNECT = 2, OP_PAIR = 3, OP_UNPAIR = 4;

    private static final int FLAG_POWERED = 1, FLAG_DISCOVERING = 2, FLAG_MORE = 4;
    private static final int DEV_BONDED = 1, DEV_CONNECTED = 2;

    private static BluetoothLink instance;

    private final Context app;
    private final Object lock = new Object();
    private byte[] last;       // latest report, ready to send
    private boolean fresh;
    private LocalSocket socket;
    private boolean started;
    private BluetoothAdapter adapter;
    private BluetoothManager manager;

    private BluetoothLink(Context c) {
        app = c.getApplicationContext();
    }

    static File socketPath(Context c) {
        return new File(Kernel.home(c), "bluetooth.sock");
    }

    static synchronized void start(Context c) {
        if (instance == null) instance = new BluetoothLink(c);
        instance.begin();
    }

    /** Called after the runtime permissions are granted: initialise the receivers and the
     *  real adapter without starting a second sending thread. */
    static synchronized void granted(Context c) {
        if (instance == null) instance = new BluetoothLink(c);
        instance.manager = c.getSystemService(BluetoothManager.class);
        instance.adapter = instance.manager != null ? instance.manager.getAdapter() : null;
        instance.begin();
    }

    /** True when the app holds the runtime permissions the bridge needs (API 31+). */
    static boolean permissionsGranted(Context c) {
        if (Build.VERSION.SDK_INT < 31) {
            return c.checkSelfPermission(android.Manifest.permission.BLUETOOTH) ==
                    PackageManager.PERMISSION_GRANTED &&
                   c.checkSelfPermission(android.Manifest.permission.BLUETOOTH_ADMIN) ==
                    PackageManager.PERMISSION_GRANTED;
        }
        return c.checkSelfPermission(android.Manifest.permission.BLUETOOTH_CONNECT) ==
                PackageManager.PERMISSION_GRANTED &&
               c.checkSelfPermission(android.Manifest.permission.BLUETOOTH_SCAN) ==
                PackageManager.PERMISSION_GRANTED;
    }

    /** The permissions to request at boot, for MainActivity to pass to requestPermissions. */
    static String[] requiredPermissions() {
        if (Build.VERSION.SDK_INT < 31)
            return new String[]{android.Manifest.permission.BLUETOOTH,
                                android.Manifest.permission.BLUETOOTH_ADMIN};
        return new String[]{android.Manifest.permission.BLUETOOTH_CONNECT,
                            android.Manifest.permission.BLUETOOTH_SCAN,
                            android.Manifest.permission.BLUETOOTH_ADVERTISE};
    }

    private void begin() {
        if (started) return;
        manager = app.getSystemService(BluetoothManager.class);
        adapter = manager != null ? manager.getAdapter() : null;
        if (!permissionsGranted(app)) {
            // Without permission publish one honest "off, no devices" snapshot so the guest
            // never sees stale data, then stop: no receiver, no requests can be honoured.
            // Leave `started` false so a later grant (MainActivity's permission result)
            // can call start() again and register the real receivers.
            publishOff();
            return;
        }
        started = true;
        IntentFilter filter = new IntentFilter();
        filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        filter.addAction(BluetoothAdapter.ACTION_SCAN_MODE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        filter.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
        filter.addAction(BluetoothDevice.ACTION_FOUND);
        BroadcastReceiver receiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                publish();
            }
        };
        if (Build.VERSION.SDK_INT >= 33)
            app.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
        else
            app.registerReceiver(receiver, filter);
        publish();
        new Thread(this::run, "bluetooth-link").start();
    }

    private void publishOff() {
        ByteBuffer b = ByteBuffer.allocate(REPORT_SIZE).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(REPORT_MAGIC);
        b.putInt(0);  // flags: powered off
        b.putInt(0);  // count
        b.putInt(0);  // reserved
        synchronized (lock) {
            last = b.array();
            fresh = true;
            lock.notifyAll();
        }
        // No reader thread: with no permission ikernel has no reason to send requests, and
        // without the link it cannot. The one snapshot still travels if a link exists.
        if (!rxStarted) {
            rxStarted = true;
            new Thread(this::run, "bluetooth-link").start();
        }
    }

    private boolean rxStarted;

    /** Builds a snapshot of what Android knows: the adapter and its bonded/connected devices. */
    private void publish() {
        if (adapter == null || !permissionsGranted(app)) {
            publishOff();
            return;
        }
        int flags = 0;
        int state = adapter.getState();
        if (state == BluetoothAdapter.STATE_ON || state == BluetoothAdapter.STATE_TURNING_ON)
            flags |= FLAG_POWERED;
        int scan = adapter.getScanMode();
        if (scan == BluetoothAdapter.SCAN_MODE_CONNECTABLE_DISCOVERABLE)
            flags |= FLAG_DISCOVERING;

        byte[] devices = new byte[MAX_DEVICES * DEVICE_SIZE];
        int count = 0;
        boolean more = false;
        java.util.Set<BluetoothDevice> seen = new java.util.HashSet<>();
        for (BluetoothDevice d : adapter.getBondedDevices()) {
            if (!addDevice(d, devices, count, seen)) continue;
            count++;
            if (count == MAX_DEVICES) { more = true; break; }
        }
        // Connected but unbonded devices (BLE, mostly) are not in getBondedDevices(). The
        // public API has no "all connected devices" list, so leave them out; a connection
        // made through this bridge pairs first, which adds it to the bonded set.
        if (more) flags |= FLAG_MORE;

        ByteBuffer b = ByteBuffer.allocate(REPORT_SIZE).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(REPORT_MAGIC);
        b.putInt(flags);
        b.putInt(count);
        b.putInt(0);
        b.put(devices, 0, count * DEVICE_SIZE);
        synchronized (lock) {
            last = b.array();
            fresh = true;
            lock.notifyAll();
        }
    }

    /** Serialises one device into the arena at index `i`; false if it cannot be described. */
    private boolean addDevice(BluetoothDevice d, byte[] out, int i, java.util.Set<BluetoothDevice> seen) {
        if (!seen.add(d)) return false;
        String address;
        try {
            address = d.getAddress();
        } catch (RuntimeException e) {
            return false;  // security exception without BLUETOOTH_CONNECT
        }
        if (address == null) return false;
        byte[] addr = parseAddress(address);
        if (addr == null) return false;

        String name = null;
        try {
            name = d.getName();
        } catch (RuntimeException ignored) {
        }
        byte[] nameBytes = (name == null ? "" : name).getBytes(java.nio.charset.StandardCharsets.UTF_8);
        if (nameBytes.length > NAME_LEN - 1) nameBytes = java.util.Arrays.copyOf(nameBytes, NAME_LEN - 1);

        int deviceClass = 0, type = 0;
        try {
            BluetoothClass cls = d.getBluetoothClass();
            if (cls != null) deviceClass = cls.getDeviceClass();
            type = d.getType();  // DEVICE_TYPE_CLASSIC=1, LE=2, DUAL=3
        } catch (RuntimeException ignored) {
        }
        int devFlags = 0;
        try {
            if (d.getBondState() == BluetoothDevice.BOND_BONDED) devFlags |= DEV_BONDED;
        } catch (RuntimeException ignored) {
        }
        devFlags |= connected(d) ? DEV_CONNECTED : 0;

        int base = i * DEVICE_SIZE;
        System.arraycopy(addr, 0, out, base, 6);
        System.arraycopy(nameBytes, 0, out, base + 6, nameBytes.length);  // rest stays zero (NUL pad)
        ByteBuffer bb = ByteBuffer.wrap(out, base + 6 + NAME_LEN, 16).order(ByteOrder.LITTLE_ENDIAN);
        bb.putInt(deviceClass);
        bb.putInt(type);
        bb.putInt(devFlags);
        bb.putInt(0);  // rssi: unknown for bonded devices
        return true;
    }

    /** True if the device has an active profile connection we can see without root. */
    private boolean connected(BluetoothDevice d) {
        if (manager == null) return false;
        for (int profile : new int[]{BluetoothProfile.HEADSET, BluetoothProfile.A2DP,
                                     BluetoothProfile.HID_DEVICE}) {
            try {
                java.util.List<BluetoothDevice> list = manager.getConnectedDevices(profile);
                if (list != null && list.contains(d)) return true;
            } catch (RuntimeException ignored) {
            }
        }
        return false;
    }

    /** Parses "XX:XX:XX:XX:XX:XX" into six bytes, matching the guest's BD_ADDR order. */
    private static byte[] parseAddress(String s) {
        String[] parts = s.split(":");
        if (parts.length != 6) return null;
        byte[] out = new byte[6];
        for (int i = 0; i < 6; i++) {
            if (parts[i].length() != 2) return null;
            try {
                out[i] = (byte) Integer.parseInt(parts[i], 16);
            } catch (NumberFormatException e) {
                return null;
            }
        }
        return out;
    }

    /** Sends the latest snapshot on every connection, and on every change. */
    private void run() {
        while (true) {
            byte[] report;
            LocalSocket s;
            synchronized (lock) {
                while (!fresh) {
                    try {
                        lock.wait();
                    } catch (InterruptedException e) {
                        return;
                    }
                }
                report = last;
                fresh = false;
                s = socket;
            }
            try {
                if (s == null) s = connect();
                OutputStream out = s.getOutputStream();
                out.write(report);
                out.flush();
            } catch (IOException e) {
                lost(s);
                try {
                    Thread.sleep(1000);
                } catch (InterruptedException x) {
                    return;
                }
            }
        }
    }

    private LocalSocket connect() throws IOException {
        LocalSocket s = new LocalSocket();
        try {
            s.connect(new LocalSocketAddress(socketPath(app).getPath(),
                    LocalSocketAddress.Namespace.FILESYSTEM));
            if (s.getPeerCredentials().getUid() != android.os.Process.myUid())
                throw new IOException("unexpected bluetooth socket peer");
        } catch (IOException e) {
            s.close();
            throw e;
        }
        synchronized (lock) {
            socket = s;
        }
        new Thread(() -> readLoop(s), "bluetooth-link-rx").start();
        return s;
    }

    /** Reads guest requests and performs them with the public Bluetooth API. */
    private void readLoop(LocalSocket s) {
        byte[] pkt = new byte[16];
        try {
            InputStream in = s.getInputStream();
            while (true) {
                int have = 0;
                while (have < pkt.length) {
                    int n = in.read(pkt, have, pkt.length - have);
                    if (n < 0) return;
                    have += n;
                }
                ByteBuffer b = ByteBuffer.wrap(pkt).order(ByteOrder.LITTLE_ENDIAN);
                if (b.getInt() != REQUEST_MAGIC) return;
                int op = b.getInt();
                byte[] addr = new byte[6];
                b.get(addr);
                applyRequest(op, addr);
            }
        } catch (IOException ignored) {
        } finally {
            lost(s);
        }
    }

    private void applyRequest(int op, byte[] addr) {
        if (!permissionsGranted(app) || adapter == null) return;
        String address = formatAddress(addr);
        BluetoothDevice device;
        try {
            device = adapter.getRemoteDevice(address);
        } catch (IllegalArgumentException e) {
            Log.w(TAG, "bad Bluetooth address from guest: " + address);
            return;
        }
        try {
            switch (op) {
                case OP_PAIR:
                    device.createBond();
                    break;
                case OP_UNPAIR:
                    // removeBond() is @hide; invoke it reflectively so the app compiles against
                    // the public SDK. Failures leave the device paired (safe no-op).
                    try {
                        java.lang.reflect.Method m = device.getClass().getMethod("removeBond");
                        m.invoke(device);
                    } catch (Exception e) {
                        Log.w(TAG, "cannot remove Bluetooth bond", e);
                    }
                    break;
                case OP_CONNECT:
                    connectDevice(device);
                    break;
                case OP_DISCONNECT:
                    disconnectDevice(device);
                    break;
                default:
                    break;
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "cannot perform Bluetooth op " + op + " on " + address, e);
        }
        // The broadcasts from the action will call publish() with the resulting state.
    }

    /** Connects a device. BLE devices use connectGatt; bonded classic devices use the
     *  profile proxy. Both are public, non-root APIs; the GATT connection is kept open. */
    private void connectDevice(BluetoothDevice device) {
        int type = device.getType();
        if (type == BluetoothDevice.DEVICE_TYPE_LE) {
            device.connectGatt(app, true, null);
            return;
        }
        // A classic connection is profile-driven. A2DP (headphones/speakers) is the case
        // iDroid's audio bridge needs; the proxy connects the device's A2DP profile.
        adapter.getProfileProxy(app, new BluetoothProfile.ServiceListener() {
            @Override
            public void onServiceConnected(int profile, BluetoothProfile proxy) {
                try {
                    java.lang.reflect.Method m = proxy.getClass().getMethod("connect", BluetoothDevice.class);
                    m.invoke(proxy, device);
                } catch (Exception e) {
                    Log.w(TAG, "cannot connect A2DP profile", e);
                } finally {
                    adapter.closeProfileProxy(profile, proxy);
                    publish();
                }
            }

            @Override
            public void onServiceDisconnected(int profile) {
            }
        }, BluetoothProfile.A2DP);
    }

    private void disconnectDevice(BluetoothDevice device) {
        int type = device.getType();
        if (type == BluetoothDevice.DEVICE_TYPE_LE) {
            // No public "disconnect all GATT" by device; the active GATT client from
            // connectGatt is the one to close, tracked below.
            BluetoothProfile gatt = activeGatt.get(device.getAddress());
            if (gatt != null) {
                try {
                    java.lang.reflect.Method m = gatt.getClass().getMethod("close");
                    m.invoke(gatt);
                } catch (Exception ignored) {
                }
                activeGatt.remove(device.getAddress());
            }
            return;
        }
        adapter.getProfileProxy(app, new BluetoothProfile.ServiceListener() {
            @Override
            public void onServiceConnected(int profile, BluetoothProfile proxy) {
                try {
                    java.lang.reflect.Method m = proxy.getClass().getMethod("disconnect", BluetoothDevice.class);
                    m.invoke(proxy, device);
                } catch (Exception e) {
                    Log.w(TAG, "cannot disconnect A2DP profile", e);
                } finally {
                    adapter.closeProfileProxy(profile, proxy);
                    publish();
                }
            }

            @Override
            public void onServiceDisconnected(int profile) {
            }
        }, BluetoothProfile.A2DP);
    }

    private final java.util.Map<String, BluetoothProfile> activeGatt = new java.util.HashMap<>();

    private static String formatAddress(byte[] a) {
        StringBuilder s = new StringBuilder(17);
        for (int i = 0; i < 6; i++) {
            if (i > 0) s.append(':');
            s.append(String.format("%02X", a[i] & 0xff));
        }
        return s.toString();
    }

    private void lost(LocalSocket s) {
        synchronized (lock) {
            if (socket != s) return;
            socket = null;
            fresh = true;
            lock.notifyAll();
        }
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
            }
        }
    }
}
