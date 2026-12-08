package io.robotclock.phone;

import android.Manifest;
import android.app.Activity;
import android.app.TimePickerDialog;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.Insets;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.text.format.DateFormat;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.time.Instant;
import java.time.ZoneId;
import java.time.ZonedDateTime;
import java.time.format.DateTimeFormatter;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class MainActivity extends Activity {
    private static final int NEARBY_REQUEST = 10;
    private static final int SYNC = 0;
    private static final int SET = 2;
    private static final int CLEAR = 4;
    private static final ZoneId BRISBANE = ZoneId.of("Australia/Brisbane");
    private static final Locale AUSTRALIA = Locale.forLanguageTag("en-AU");
    private static final DateTimeFormatter ALARM_TEXT =
            DateTimeFormatter.ofPattern("EEE d MMM · HH:mm", AUSTRALIA);
    private static final String[] NEARBY = {
        Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT
    };

    private final ExecutorService network = Executors.newSingleThreadExecutor();
    private TextView status;
    private TextView reading;
    private TextView alarm;
    private Button[] buttons;
    private RobotLink link;
    private int sequence = (int) (System.nanoTime() % 253) & 0xff;
    private int pendingAction;
    private int selectedHour;
    private int selectedMinute;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        scroll.setBackgroundColor(Color.rgb(14, 25, 29));
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        scroll.addView(content);
        scroll.setOnApplyWindowInsetsListener((view, windowInsets) -> {
            Insets insets = windowInsets.getInsets(WindowInsets.Type.systemBars());
            content.setPadding(dp(24) + insets.left, dp(30) + insets.top,
                    dp(24) + insets.right, dp(24) + insets.bottom);
            return windowInsets;
        });

        TextView title = text("Pip Desktop Buddy", 30, 0xffedf7f4);
        title.setTypeface(Typeface.DEFAULT, Typeface.BOLD);
        content.addView(title);
        content.addView(text("Brisbane time and weather", 16, 0xffa7c5bf));
        TextView help = text("Hold both of Pip’s touch pads for two seconds before sending.", 15, 0xffdcebea);
        add(content, help, 22);

        LinearLayout clockCard = card();
        reading = text("Time and weather ready to sync", 18, 0xffedf7f4);
        clockCard.addView(reading);
        Button sync = action("Sync time and weather", true);
        add(clockCard, sync, 12);
        sync.setOnClickListener(v -> withPermission(SYNC));
        add(content, clockCard, 18);

        LinearLayout alarmCard = card();
        alarmCard.addView(text("Robot alarm", 21, 0xffedf7f4));
        alarm = text("", 15, 0xffb5d1cc);
        showStoredAlarm();
        add(alarmCard, alarm, 5);
        Button set = action("Set alarm", false);
        Button clear = action("Clear alarm", false);
        add(alarmCard, set, 10);
        add(alarmCard, clear, 4);
        set.setOnClickListener(v -> pickAlarm());
        clear.setOnClickListener(v -> withPermission(CLEAR));
        add(content, alarmCard, 16);

        status = text("Ready", 15, 0xff9ce4cb);
        status.setAccessibilityLiveRegion(android.view.View.ACCESSIBILITY_LIVE_REGION_POLITE);
        add(content, status, 18);
        buttons = new Button[]{sync, set, clear};
        setContentView(scroll);
    }

    private void pickAlarm() {
        ZonedDateTime now = ZonedDateTime.now(BRISBANE).plusMinutes(5);
        new TimePickerDialog(this, (view, hour, minute) -> {
            selectedHour = hour;
            selectedMinute = minute;
            withPermission(SET);
        }, now.getHour(), now.getMinute(), DateFormat.is24HourFormat(this)).show();
    }

    private boolean hasNearbyPermission() {
        for (String permission : NEARBY) {
            if (checkSelfPermission(permission) != PackageManager.PERMISSION_GRANTED) {
                return false;
            }
        }
        return true;
    }

    private void withPermission(int action) {
        if (hasNearbyPermission()) {
            send(action);
        } else {
            pendingAction = action;
            requestPermissions(NEARBY, NEARBY_REQUEST);
        }
    }

    @Override public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(requestCode, permissions, results);
        if (requestCode != NEARBY_REQUEST) return;
        if (hasNearbyPermission()) {
            send(pendingAction);
        } else {
            status.setText("Nearby devices permission is required to reach the robot.");
        }
    }

    private void send(int action) {
        for (Button button : buttons) button.setEnabled(false);
        status.setText(action == SYNC ? "Fetching time and weather…" : "Getting the current time…");
        network.execute(() -> {
            NetworkSnapshot snapshot = NetworkSnapshot.fetch(action == SYNC);
            runOnUiThread(() -> {
                if (isDestroyed() || isFinishing()) return;
                long epoch = snapshot.epochSeconds();
                ZonedDateTime now = Instant.ofEpochSecond(epoch).atZone(BRISBANE);
                long alarmEpoch = 0;
                if (action == SET) {
                    ZonedDateTime chosen = now.withHour(selectedHour).withMinute(selectedMinute)
                            .withSecond(0).withNano(0);
                    if (!chosen.isAfter(now)) chosen = chosen.plusDays(1);
                    alarmEpoch = chosen.toEpochSecond();
                }
                if (action == SYNC) {
                    String degrees = snapshot.tempTenths == null ? "Weather unavailable"
                            : String.format(AUSTRALIA, "%.1f °C", snapshot.tempTenths / 10.0);
                    reading.setText(ALARM_TEXT.format(now) + " AEST\n" + degrees);
                }
                final long deadline = alarmEpoch;
                byte flags = (byte) (action | (snapshot.tempTenths == null ? 0 : 1));
                sequence = sequence % 255 + 1;
                byte[] data = ByteBuffer.allocate(13).order(ByteOrder.LITTLE_ENDIAN)
                        .put((byte) 1).put(flags).putInt((int) epoch)
                        .putShort(snapshot.tempTenths == null ? 0 : snapshot.tempTenths)
                        .putInt((int) deadline).put((byte) sequence).array();
                link = new RobotLink(MainActivity.this, data, snapshot::epochSeconds, new RobotLink.Listener() {
                    @Override public void progress(String message) {
                        status.setText(message);
                    }
                    @Override public void completed(String error) {
                        link = null;
                        for (Button button : buttons) button.setEnabled(true);
                        if (error != null) {
                            status.setText(error);
                            return;
                        }
                        if (action == SET || action == CLEAR) {
                            getPreferences(MODE_PRIVATE).edit().putLong("alarm", deadline).apply();
                            showStoredAlarm();
                            status.setText(action == SET ? "Alarm saved on the robot." : "Alarm cleared on the robot.");
                        } else {
                            String timeSource = snapshot.fromNtp ? "Australian NTP" : "phone clock";
                            status.setText(snapshot.tempTenths == null
                                    ? "Time sent using the " + timeSource + ". Weather unavailable."
                                    : "Time and weather sent. Time source: " + timeSource + ".");
                        }
                    }
                });
                link.start();
            });
        });
    }

    private void showStoredAlarm() {
        long time = getPreferences(MODE_PRIVATE).getLong("alarm", 0);
        if (time == 0) {
            alarm.setText("Set a one-time Brisbane alarm. The robot will display ALARM.");
        } else {
            String date = ALARM_TEXT.format(Instant.ofEpochSecond(time).atZone(BRISBANE));
            alarm.setText((time > System.currentTimeMillis() / 1000 ? "Last set for " : "Last scheduled for ")
                    + date + " AEST");
        }
    }

    @Override protected void onDestroy() {
        if (link != null) link.cancel();
        network.shutdownNow();
        super.onDestroy();
    }

    private TextView text(String message, int size, int color) {
        TextView view = new TextView(this);
        view.setText(message);
        view.setTextSize(size);
        view.setTextColor(color);
        return view;
    }

    private LinearLayout card() {
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        layout.setPadding(dp(16), dp(16), dp(16), dp(16));
        layout.setBackground(background(0xff21363a));
        return layout;
    }

    private Button action(String label, boolean primary) {
        Button button = new Button(this);
        button.setText(label);
        button.setAllCaps(false);
        button.setTextSize(16);
        button.setTextColor(primary ? 0xff102923 : 0xffe2f1ee);
        button.setBackground(background(primary ? 0xff9ce4cb : 0xff30494d));
        button.setMinHeight(dp(48));
        return button;
    }

    private GradientDrawable background(int color) {
        GradientDrawable drawable = new GradientDrawable();
        drawable.setColor(color);
        drawable.setCornerRadius(dp(12));
        return drawable;
    }

    private void add(LinearLayout parent, android.view.View child, int marginTop) {
        LinearLayout.LayoutParams layout = new LinearLayout.LayoutParams(-1, -2);
        layout.topMargin = dp(marginTop);
        parent.addView(child, layout);
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
