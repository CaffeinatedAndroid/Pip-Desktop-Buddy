package io.robotclock.phone;

import android.os.SystemClock;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.Arrays;
import javax.net.ssl.HttpsURLConnection;
import org.json.JSONObject;

final class NetworkSnapshot {
    private static final String WEATHER = "https://api.open-meteo.com/v1/forecast"
            + "?latitude=-27.47&longitude=153.03&current=temperature_2m"
            + "&temperature_unit=celsius&forecast_days=1";
    // Difference between the NTP 1900 epoch and Unix 1970 epoch.
    private static final long NTP_EPOCH_SECONDS = 2208988800L;
    final long timeMillis;
    final long sampledAt;
    final boolean fromNtp;
    final Short tempTenths;

    // Store the time sample plus monotonic sample instant to avoid later clock drift.
    private NetworkSnapshot(long timeMillis, long sampledAt, boolean fromNtp, Short temperature) {
        this.timeMillis = timeMillis;
        this.sampledAt = sampledAt;
        this.fromNtp = fromNtp;
        tempTenths = temperature;
    }

    // ===== 01. Fetch requested weather and select NTP/phone time =====
    // Gather optional weather and use NTP when reachable, else Android system time.
    static NetworkSnapshot fetch(boolean includeWeather) {
        Short temperature = null;
        // A weather failure is non-fatal: manual time sync can still proceed.
        if (includeWeather) {
            try {
                temperature = fetchWeather();
            } catch (Exception ignored) {
                // Time can still be sent if weather is temporarily unavailable.
            }
        }
        try {
            long[] ntp = fetchNtp();
            return new NetworkSnapshot(ntp[0], ntp[1], true, temperature);
        } catch (Exception ignored) {
            return new NetworkSnapshot(System.currentTimeMillis(),
                    SystemClock.elapsedRealtime(), false, temperature);
        }
    }

    // Advance the captured time by elapsed realtime while Bluetooth connects.
    long epochSeconds() {
        return (timeMillis + SystemClock.elapsedRealtime() - sampledAt) / 1000;
    }

    // ===== 02. Open-Meteo HTTPS request and response validation =====
    // HTTPS GET with timeouts, bounded response size, and numeric range validation.
    private static Short fetchWeather() throws Exception {
        HttpsURLConnection connection = (HttpsURLConnection) new URL(WEATHER).openConnection();
        connection.setConnectTimeout(4500);
        connection.setReadTimeout(4500);
        try {
            if (connection.getResponseCode() != 200) {
                return null;
            }
            try (InputStream stream = connection.getInputStream();
                 ByteArrayOutputStream bytes = new ByteArrayOutputStream()) {
                byte[] chunk = new byte[512];
                int count;
                while ((count = stream.read(chunk)) != -1) {
                    if (bytes.size() + count > 16384) {
                        return null;
                    }
                    bytes.write(chunk, 0, count);
                }
                double value = new JSONObject(bytes.toString(StandardCharsets.UTF_8.name()))
                        .getJSONObject("current").getDouble("temperature_2m");
                return Double.isFinite(value) && value >= -100 && value <= 100
                        ? (short) Math.round(value * 10) : null;
            }
        } finally {
            connection.disconnect();
        }
    }

    // ===== 03. NTP packet exchange and server response validation =====
    // Exchange the 48-byte NTP message and validate the server reply before use.
    private static long[] fetchNtp() throws Exception {
        InetAddress host = InetAddress.getByName("au.pool.ntp.org");
        byte[] request = new byte[48];
        request[0] = 0x23;
        ByteBuffer.wrap(request).order(ByteOrder.BIG_ENDIAN).putInt(40,
                (int) (System.currentTimeMillis() / 1000 + NTP_EPOCH_SECONDS))
                .putInt(44, new SecureRandom().nextInt());
        try (DatagramSocket socket = new DatagramSocket()) {
            socket.connect(host, 123);
            socket.setSoTimeout(1800);
            long sent = SystemClock.elapsedRealtime();
            socket.send(new DatagramPacket(request, request.length));
            byte[] reply = new byte[512];
            DatagramPacket response = new DatagramPacket(reply, reply.length);
            socket.receive(response);
            long received = SystemClock.elapsedRealtime();
            // NTP mode, leap indicator, and stratum reject malformed/unsynchronized replies.
            int mode = reply[0] & 7;
            int stratum = Byte.toUnsignedInt(reply[1]);
            if (response.getLength() < 48 || mode != 4 || (reply[0] & 0xc0) == 0xc0
                    || stratum < 1 || stratum > 15
                    || !Arrays.equals(Arrays.copyOfRange(request, 40, 48),
                                      Arrays.copyOfRange(reply, 24, 32))) {
                throw new IllegalStateException("Invalid NTP reply");
            }
            ByteBuffer fields = ByteBuffer.wrap(reply);
            long seconds = Integer.toUnsignedLong(fields.getInt(40));
            long fraction = Integer.toUnsignedLong(fields.getInt(44));
            if (seconds < NTP_EPOCH_SECONDS) {
                seconds += 1L << 32;
            }
            if ((seconds & 0xffffffffL) == 0 && fraction == 0) {
                throw new IllegalStateException("Missing NTP timestamp");
            }
            // Estimate time at receive using the server transmit timestamp plus half RTT.
            long unixMs = (seconds - NTP_EPOCH_SECONDS) * 1000
                    + ((fraction * 1000) >>> 32) + (received - sent) / 2;
            return new long[]{unixMs, received};
        }
    }
}
