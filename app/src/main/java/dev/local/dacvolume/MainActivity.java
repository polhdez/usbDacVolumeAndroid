package dev.local.dacvolume;

import android.Manifest;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.View;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.content.ContextCompat;
import androidx.core.content.IntentCompat;

import com.google.android.material.chip.Chip;
import com.google.android.material.slider.Slider;

import dev.local.dacvolume.databinding.ActivityMainBinding;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class MainActivity extends AppCompatActivity {
    private static final String ACTION_USB_PERMISSION = "dev.local.dacvolume.USB_PERMISSION";
    private static final int REQUEST_MIC = 1;

    private static final String PREF_TARGET_DB = "targetDb";
    private static final String PREF_AUTO_APPLY = "autoApply";
    private static final String PREF_LAST_APPLY = "lastApplyElapsed";

    private static final float DEFAULT_DB = -20f;
    private static final float SLIDER_FLOOR_DB = -80f;  // nobody needs the slider to go lower
    private static final int[] PRESETS_DB = {0, -10, -20, -30, -40, -50};

    private ActivityMainBinding b;
    private UsbManager usb;
    private SharedPreferences prefs;
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final Handler main = new Handler(Looper.getMainLooper());

    private UsbDevice device;
    private boolean busy;
    /** True when this launch came from plugging the DAC in, so we should apply and close. */
    private boolean launchedByAttach;

    private final BroadcastReceiver usbReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            UsbDevice d = IntentCompat.getParcelableExtra(intent, UsbManager.EXTRA_DEVICE, UsbDevice.class);
            String action = intent.getAction();
            if (ACTION_USB_PERMISSION.equals(action)) {
                if (d != null && intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                    onDeviceReady(d);
                } else {
                    setStatus(hasMicPermission()
                            ? "USB access was denied."
                            : "USB access was denied. Allow microphone access above, then try again.");
                }
            } else if (UsbManager.ACTION_USB_DEVICE_DETACHED.equals(action)) {
                if (device != null && d != null && d.getDeviceName().equals(device.getDeviceName())) {
                    device = null;
                    showDevice();
                    setStatus("");
                }
            }
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        b = ActivityMainBinding.inflate(getLayoutInflater());
        setContentView(b.getRoot());

        usb = getSystemService(UsbManager.class);
        prefs = getSharedPreferences("settings", MODE_PRIVATE);

        IntentFilter filter = new IntentFilter(ACTION_USB_PERMISSION);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        ContextCompat.registerReceiver(this, usbReceiver, filter, ContextCompat.RECEIVER_NOT_EXPORTED);

        b.autoApply.setChecked(prefs.getBoolean(PREF_AUTO_APPLY, true));
        b.autoApply.setOnCheckedChangeListener(
                (v, checked) -> prefs.edit().putBoolean(PREF_AUTO_APPLY, checked).apply());

        b.micButton.setOnClickListener(
                v -> requestPermissions(new String[] {Manifest.permission.RECORD_AUDIO}, REQUEST_MIC));

        b.slider.setLabelFormatter(DacVolume::formatDb);
        b.slider.addOnChangeListener((s, value, fromUser) -> {
            if (fromUser) b.targetDb.setText(DacVolume.formatDb(value));
        });
        b.slider.addOnSliderTouchListener(new Slider.OnSliderTouchListener() {
            @Override public void onStartTrackingTouch(@NonNull Slider s) {}

            @Override public void onStopTrackingTouch(@NonNull Slider s) {
                chooseTarget(s.getValue());
            }
        });

        showTarget();
        showDevice();
        handleIntent(getIntent());
    }

    @Override
    protected void onNewIntent(@NonNull Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        handleIntent(intent);
    }

    @Override
    protected void onResume() {
        super.onResume();
        b.micCard.setVisibility(hasMicPermission() ? View.GONE : View.VISIBLE);
    }

    @Override
    protected void onDestroy() {
        unregisterReceiver(usbReceiver);
        worker.shutdown();
        super.onDestroy();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, @NonNull String[] permissions,
                                           @NonNull int[] results) {
        super.onRequestPermissionsResult(requestCode, permissions, results);
        if (requestCode != REQUEST_MIC) return;
        b.micCard.setVisibility(hasMicPermission() ? View.GONE : View.VISIBLE);
        if (hasMicPermission() && device == null) findDevice();
    }

    // ---- Finding the DAC ----

    private void handleIntent(Intent intent) {
        UsbDevice attached = UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(intent.getAction())
                ? IntentCompat.getParcelableExtra(intent, UsbManager.EXTRA_DEVICE, UsbDevice.class)
                : null;
        if (attached != null && DacVolume.isAudioDevice(attached)) {
            // Resetting the DAC after setting it shouldn't re-announce it, but guard against a
            // loop just in case.
            long sinceLast = SystemClock.elapsedRealtime() - prefs.getLong(PREF_LAST_APPLY, -100_000);
            launchedByAttach = prefs.getBoolean(PREF_AUTO_APPLY, true)
                    && (sinceLast < 0 || sinceLast > 10_000);
            if (usb.hasPermission(attached)) onDeviceReady(attached);
            else requestUsbPermission(attached);
        } else {
            launchedByAttach = false;
            findDevice();
        }
    }

    private void findDevice() {
        for (UsbDevice d : usb.getDeviceList().values()) {
            if (!DacVolume.isAudioDevice(d)) continue;
            if (usb.hasPermission(d)) onDeviceReady(d);
            else requestUsbPermission(d);
            return;
        }
        device = null;
        showDevice();
    }

    private void requestUsbPermission(UsbDevice d) {
        Intent i = new Intent(ACTION_USB_PERMISSION).setPackage(getPackageName());
        // Mutable so the system can add EXTRA_DEVICE and EXTRA_PERMISSION_GRANTED.
        PendingIntent pi = PendingIntent.getBroadcast(this, 0, i, PendingIntent.FLAG_MUTABLE);
        usb.requestPermission(d, pi);
    }

    private void onDeviceReady(UsbDevice d) {
        device = d;
        showDevice();
        if (launchedByAttach) {
            launchedByAttach = false;
            apply(true);
        } else if (cachedRange(d) == null) {
            probe();
        }
    }

    // ---- Talking to it ----

    private void probe() {
        UsbDevice d = device;
        if (d == null || busy) return;
        setBusy(true, "Reading the DAC's volume range…");
        worker.execute(() -> {
            DacVolume.Result r = DacVolume.probe(usb, d);
            main.post(() -> {
                setBusy(false, null);
                if (!r.ok()) {
                    setStatus(DacVolume.describe(r.status));
                    return;
                }
                saveRange(d, r);
                showDevice();
                setStatus("Right now the DAC is at " + DacVolume.formatDb(DacVolume.toDb(r.current))
                        + ". Pick a level to set it.");
            });
        });
    }

    private void chooseTarget(float db) {
        prefs.edit().putFloat(PREF_TARGET_DB, db).apply();
        showTarget();
        apply(false);
    }

    private void apply(boolean thenClose) {
        UsbDevice d = device;
        if (d == null) {
            setStatus("Plug in your DAC to set this.");
            return;
        }
        if (busy) return;
        float target = prefs.getFloat(PREF_TARGET_DB, DEFAULT_DB);
        setBusy(true, "Setting the DAC to " + DacVolume.formatDb(target) + "…");
        worker.execute(() -> {
            DacVolume.Result r = DacVolume.set(usb, d, DacVolume.fromDb(target));
            main.post(() -> {
                setBusy(false, null);
                prefs.edit().putLong(PREF_LAST_APPLY, SystemClock.elapsedRealtime()).apply();
                String msg;
                if (r.ok()) {
                    saveRange(d, r);
                    showDevice();
                    msg = "DAC set to " + DacVolume.formatDb(DacVolume.toDb(r.current));
                    if (Math.abs(DacVolume.toDb(r.current) - target) > 0.6f)
                        msg += " (closest it supports)";
                } else {
                    msg = DacVolume.describe(r.status);
                }
                setStatus(msg);
                if (thenClose) {
                    Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
                    if (r.ok()) finishAndRemoveTask();
                }
            });
        });
    }

    // ---- Range cache (reading it costs a sound dropout, so only do it once per DAC model) ----

    private String rangeKey(UsbDevice d) {
        return "range_" + d.getVendorId() + "_" + d.getProductId();
    }

    private void saveRange(UsbDevice d, DacVolume.Result r) {
        prefs.edit().putString(rangeKey(d), r.min + "," + r.max + "," + r.step).apply();
    }

    /** {min, max, step} in 1/256 dB, or null if this DAC model hasn't been read yet. */
    private int[] cachedRange(UsbDevice d) {
        String s = prefs.getString(rangeKey(d), null);
        if (s == null) return null;
        String[] p = s.split(",");
        try {
            return new int[] {Integer.parseInt(p[0]), Integer.parseInt(p[1]), Integer.parseInt(p[2])};
        } catch (RuntimeException e) {
            return null;
        }
    }

    // ---- UI ----

    private void showDevice() {
        int[] range = device == null ? null : cachedRange(device);
        if (device == null) {
            b.deviceName.setText(R.string.no_device);
        } else {
            String name = device.getProductName();
            b.deviceName.setText(name != null && !name.isEmpty() ? name : "USB audio device");
        }

        float lo, hi;
        if (range != null) {
            float minDb = DacVolume.toDb(range[0]), maxDb = DacVolume.toDb(range[1]);
            b.range.setText("Hardware range: " + DacVolume.formatDb(minDb) + " to "
                    + DacVolume.formatDb(maxDb));
            lo = (float) Math.ceil(Math.max(minDb, SLIDER_FLOOR_DB));
            hi = (float) Math.floor(maxDb);
            if (hi <= lo) hi = lo + 1;
        } else {
            b.range.setText("");
            lo = -60f;
            hi = 0f;
        }
        b.slider.setValueFrom(lo);  // the slider only validates these when it next draws
        b.slider.setValueTo(hi);
        showTarget();
        buildPresets(lo, hi);
    }

    private void showTarget() {
        float target = prefs.getFloat(PREF_TARGET_DB, DEFAULT_DB);
        b.targetDb.setText(DacVolume.formatDb(target));
        float v = Math.round(target);
        v = Math.max(b.slider.getValueFrom(), Math.min(b.slider.getValueTo(), v));
        b.slider.setValue(v);
    }

    private void buildPresets(float lo, float hi) {
        b.presets.removeAllViews();
        for (int db : PRESETS_DB) {
            if (db < lo || db > hi) continue;
            Chip chip = new Chip(this);
            chip.setText(DacVolume.formatDb(db));
            chip.setOnClickListener(v -> chooseTarget(db));
            b.presets.addView(chip);
        }
    }

    private void setBusy(boolean isBusy, String message) {
        busy = isBusy;
        b.slider.setEnabled(!isBusy);
        for (int i = 0; i < b.presets.getChildCount(); i++) b.presets.getChildAt(i).setEnabled(!isBusy);
        if (message != null) setStatus(message);
    }

    private void setStatus(String s) {
        b.status.setText(s);
    }

    private boolean hasMicPermission() {
        return checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
    }
}
