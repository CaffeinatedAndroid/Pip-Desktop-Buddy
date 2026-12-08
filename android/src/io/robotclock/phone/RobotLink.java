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

    interface Listener {
        void progress(String status);
        void completed(String error);
    }

    private final Context context;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Listener listener;
    private final byte[] packet;
    private final LongSupplier clock;
    private BluetoothLeScanner scanner;
    private boolean scanning;
    private BluetoothGatt connection;
    private BluetoothGattCharacteristic statusCharacteristic;
    private boolean closed;
    private int statusAttempts;

    RobotLink(Context context, byte[] packet, LongSupplier clock, Listener listener) {
        this.context = context;
        this.packet = packet;
        this.clock = clock;
        this.listener = listener;
    }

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

    private final ScanCallback scan = new ScanCallback() {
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

        @Override public void onServicesDiscovered(BluetoothGatt link, int status) {
            handler.post(() -> {
                if (closed || link != connection) return;
                BluetoothGattService service = link.getService(SERVICE);
                BluetoothGattCharacteristic data = service == null ? null : service.getCharacteristic(DATA);
                statusCharacteristic = service == null ? null : service.getCharacteristic(STATUS);
                if (status != BluetoothGatt.GATT_SUCCESS || data == null || statusCharacteristic == null) {
                    finish("The robot needs the companion firmware.");
                    return;
                }
                ByteBuffer.wrap(packet).order(ByteOrder.LITTLE_ENDIAN).putInt(2, (int) clock.getAsLong());
                listener.progress("Sending to the robot…");
                boolean sent;
                if (Build.VERSION.SDK_INT >= 33) {
                    sent = link.writeCharacteristic(data, packet, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
                            == BluetoothStatusCodes.SUCCESS;
                } else {
                    data.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
                    data.setValue(packet);
                    sent = link.writeCharacteristic(data);
                }
                if (!sent) finish("Could not send data to the robot.");
            });
        }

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

    private void handleStatus(BluetoothGatt link, byte[] value, int status) {
        handler.post(() -> {
            if (closed || link != connection) return;
            if (status != BluetoothGatt.GATT_SUCCESS || value == null || value.length != 2) {
                finish("Could not read the robot’s response.");
            } else if (value[0] != packet[12] || value[1] == 0) {
                handler.postDelayed(this::readStatus, 180);
            } else {
                switch (value[1]) {
                    case 1: finish(null); break;
                    case 2: finish("Robot Bluetooth window expired. Hold both pads and retry."); break;
                    case 3: finish("Robot rejected the time or alarm date."); break;
                    case 4: finish("Robot could not save the alarm."); break;
                    case 6: finish("Robot could not set its clock."); break;
                    default: finish("Robot is busy. Try again."); break;
                }
            }
        });
    }

    private void readStatus() {
        if (closed) return;
        if (++statusAttempts > 7 || !connection.readCharacteristic(statusCharacteristic)) {
            finish("No confirmation received from the robot.");
        }
    }

    private void stopScan() {
        if (scanning) {
            scanning = false;
            scanner.stopScan(scan);
        }
    }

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

    private void finish(String error) {
        if (closed) return;
        cancel();
        listener.completed(error);
    }
}
