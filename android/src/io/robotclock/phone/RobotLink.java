package io.robotclock.phone;

import android.annotation.SuppressLint;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.BluetoothStatusCodes;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanFilter;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelUuid;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Collections;
import java.util.function.LongSupplier;
import java.util.UUID;

@SuppressLint("MissingPermission")
final class RobotLink {
    private static final UUID SERVICE = UUID.fromString("9b07a601-ae5f-4d02-bdbf-64beaa128107");
    private static final UUID DATA = UUID.fromString("9b07a602-ae5f-4d02-bdbf-64beaa128107");
    private static final UUID STATUS = UUID.fromString("9b07a603-ae5f-4d02-bdbf-64beaa128107");
    private static final UUID WIFI_CONFIG = UUID.fromString("9b07a604-ae5f-4d02-bdbf-64beaa128107");

    interface Listener {
        void progress(String status);
        void completed(String error);
    }

    private final Context context;
    // Android BLE callbacks are marshalled onto the main looper before touching views.
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Listener listener;
    private final byte[] packet;
    private final LongSupplier clock;
    private final boolean provisioningWifi;
    private BluetoothGattCharacteristic writeCharacteristic;
    private BluetoothLeScanner scanner;
    private boolean scanning;
    private BluetoothGatt connection;
    private BluetoothGattCharacteristic statusCharacteristic;
    private boolean closed;
    private int statusAttempts;

    // Carry either a manual packet or Wi-Fi packet through one BLE connection lifecycle.
    RobotLink(Context context, byte[] packet, LongSupplier clock, boolean provisioningWifi, Listener listener) {
        this.context = context;
        this.packet = packet;
        this.clock = clock;
        this.provisioningWifi = provisioningWifi;
        this.listener = listener;
    }

    // ===== 01. Discover Pip during its short BLE advertising window =====
    void start() {
        try {
            BluetoothManager manager = context.getSystemService(BluetoothManager.class);
            BluetoothAdapter adapter = manager == null ? null : manager.getAdapter();
            if (adapter == null || !adapter.isEnabled()) {
                finish("Turn on Bluetooth and try again.");
                return;
            }
            scanner = adapter.getBluetoothLeScanner();
            if (scanner == null) {
                finish("Bluetooth scanning is unavailable.");
                return;
            }
            // Filter by Pip service UUID so nearby BLE devices are ignored.
            ScanFilter filter = new ScanFilter.Builder().setServiceUuid(new ParcelUuid(SERVICE)).build();
            ScanSettings settings = new ScanSettings.Builder()
                    .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build();
            listener.progress("Looking for Pip…");
            scanner.startScan(Collections.singletonList(filter), settings, scan);
            scanning = true;
            handler.postDelayed(() -> finish(scanning
                    ? "Robot not found. Hold both robot touch pads for two seconds and retry."
                    : "Robot took too long to respond. Reopen its Bluetooth window and retry."), 18000);
        } catch (SecurityException ignored) {
            finish("Allow Nearby devices in Android settings.");
        }
    }

    // ===== 02. Connect, negotiate MTU, and write manual or Wi-Fi data =====
    private final ScanCallback scan = new ScanCallback() {
        // Stop scanning as soon as Pip is found, then connect to that device.
        @Override public void onScanResult(int callbackType, ScanResult result) {
            handler.post(() -> {
                if (!scanning || closed) return;
                stopScan();
                listener.progress("Connecting to Pip…");
                connection = result.getDevice().connectGatt(context, false, gatt, BluetoothDevice.TRANSPORT_LE);
                if (connection == null) finish("Could not connect to the robot.");
            });
        }

        @Override public void onScanFailed(int error) {
            handler.post(() -> finish("Bluetooth scan could not start (" + error + ")."));
        }
    };

    private final BluetoothGattCallback gatt = new BluetoothGattCallback() {
        // Discover GATT characteristics after connect, and report disconnect/failure.
        @Override public void onConnectionStateChange(BluetoothGatt link, int status, int state) {
            handler.post(() -> {
                if (closed || link != connection) return;
                if (status == BluetoothGatt.GATT_SUCCESS && state == BluetoothProfile.STATE_CONNECTED) {
                    if (!link.discoverServices()) finish("Could not discover the robot service.");
                } else if (state == BluetoothProfile.STATE_DISCONNECTED || status != BluetoothGatt.GATT_SUCCESS) {
                    finish("The robot disconnected. Reopen its Bluetooth window and retry.");
                }
            });
        }

        // Select the Wi-Fi or manual data characteristic and send the packet.
        @Override public void onServicesDiscovered(BluetoothGatt link, int status) {
            handler.post(() -> {
                if (closed || link != connection) return;
                BluetoothGattService service = link.getService(SERVICE);
                BluetoothGattCharacteristic data = service == null ? null : service.getCharacteristic(DATA);
                BluetoothGattCharacteristic wifi = service == null ? null : service.getCharacteristic(WIFI_CONFIG);
                statusCharacteristic = service == null ? null : service.getCharacteristic(STATUS);
                // Reuse the same connection/status flow but target the right write endpoint.
                writeCharacteristic = provisioningWifi ? wifi : data;
                if (status != BluetoothGatt.GATT_SUCCESS || writeCharacteristic == null || statusCharacteristic == null) {
                    finish("Pip needs the matching companion firmware.");
                    return;
                }
                if (!provisioningWifi) {
                    ByteBuffer.wrap(packet).order(ByteOrder.LITTLE_ENDIAN).putInt(2, (int) clock.getAsLong());
                }
                listener.progress(provisioningWifi ? "Sending Wi-Fi details to Pip…" : "Sending to Pip…");
                if (packet.length > 20 && !link.requestMtu(128)) {
                    finish("Could not prepare Bluetooth for Wi-Fi setup.");
                    return;
                }
                if (packet.length > 20) return;
                writePacket(link);
            });
        }

        // Large Wi-Fi packets must fit inside the negotiated ATT payload.
        @Override public void onMtuChanged(BluetoothGatt link, int mtu, int status) {
            handler.post(() -> {
                if (closed || link != connection) return;
                if (status != BluetoothGatt.GATT_SUCCESS || mtu < packet.length + 3) {
                    finish("Bluetooth could not send these Wi-Fi details in one transfer.");
                } else {
                    writePacket(link);
                }
            });
        }

        // Credential packets can exceed BLE's default 20-byte write payload.
        // Android 13 added a value-taking write API; keep the legacy path for Android 12.
        private void writePacket(BluetoothGatt link) {
            boolean sent;
            if (Build.VERSION.SDK_INT >= 33) {
                sent = link.writeCharacteristic(writeCharacteristic, packet, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
                        == BluetoothStatusCodes.SUCCESS;
            } else {
                writeCharacteristic.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
                writeCharacteristic.setValue(packet);
                sent = link.writeCharacteristic(writeCharacteristic);
            }
            if (!sent) finish("Could not send data to Pip.");
        }

        // After a successful write, poll the robot status characteristic.
        @Override public void onCharacteristicWrite(BluetoothGatt link,
                BluetoothGattCharacteristic characteristic, int status) {
            handler.post(() -> {
                if (closed || link != connection) return;
                if (status == BluetoothGatt.GATT_SUCCESS) {
                    handler.postDelayed(RobotLink.this::readStatus, 200);
                } else {
                    finish("The robot rejected the Bluetooth write.");
                }
            });
        }

        @Override public void onCharacteristicRead(BluetoothGatt link,
                BluetoothGattCharacteristic characteristic, byte[] value, int status) {
            handleStatus(link, value, status);
        }

        @Override public void onCharacteristicRead(BluetoothGatt link,
                BluetoothGattCharacteristic characteristic, int status) {
            handleStatus(link, characteristic.getValue(), status);
        }
    };

    // ===== 03. Read Pip acknowledgment and report success/failure =====
    // Match the response to this request ID and translate result codes for the UI.
    private void handleStatus(BluetoothGatt link, byte[] value, int status) {
        handler.post(() -> {
            if (closed || link != connection) return;
            // The ID prevents a delayed response from being mistaken for this request.
            if (status != BluetoothGatt.GATT_SUCCESS || value == null || value.length != 2) {
                finish("Could not read the robot’s response.");
            } else if (value[0] != packet[packet.length - 1] || value[1] == 0) {
                handler.postDelayed(this::readStatus, 180);
            } else {
                switch (value[1]) {
                    case 1: finish(null); break;
                    case 2: finish("Robot Bluetooth window expired. Hold both pads and retry."); break;
                    case 3: finish("Robot rejected the time or alarm date."); break;
                    case 4: finish(provisioningWifi ? "Pip could not save the Wi-Fi details." : "Robot could not save the alarm."); break;
                    case 6: finish("Pip could not set its clock."); break;
                    default: finish("Robot is busy. Try again."); break;
                }
            }
        });
    }

    // Retry while the robot is still processing; stop after a bounded number of reads.
    private void readStatus() {
        if (closed) return;
        if (++statusAttempts > 7 || !connection.readCharacteristic(statusCharacteristic)) {
            finish("No confirmation received from the robot.");
        }
    }

    // ===== 04. Close BLE resources safely =====
    private void stopScan() {
        if (scanning) {
            scanning = false;
            scanner.stopScan(scan);
        }
    }

    // Close every active BLE resource and cancel all scheduled callbacks.
    void cancel() {
        if (closed) return;
        closed = true;
        handler.removeCallbacksAndMessages(null);
        stopScan();
        if (connection != null) {
            connection.disconnect();
            connection.close();
            connection = null;
        }
    }

    // Deliver one terminal result and make the connection cleanup idempotent.
    private void finish(String error) {
        if (closed) return;
        cancel();
        listener.completed(error);
    }
}
