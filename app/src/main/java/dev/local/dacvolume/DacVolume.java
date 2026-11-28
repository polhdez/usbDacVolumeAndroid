package dev.local.dacvolume;

import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbManager;

/** Talks to the DAC through libdacvolume.so. Volumes are in 1/256 dB, as USB Audio defines them. */
final class DacVolume {
    static {
        System.loadLibrary("dacvolume");
    }

    // Mirrors Status in dac_volume.cpp.
    static final int OK = 0;
    static final int ERR_OPEN = -1;
    static final int ERR_NO_AUDIO_CONTROL = -2;
    static final int ERR_NO_VOLUME = -3;
    static final int ERR_CLAIM = -4;
    static final int ERR_READ_RANGE = -5;
    static final int ERR_WRITE = -6;

    static final class Result {
        final int status, min, max, step, current;

        Result(int[] r) {
            status = r[0];
            min = r[1];
            max = r[2];
            step = r[3];
            current = r[4];
        }

        Result(int status) {
            this(new int[] {status, 0, 0, 0, 0});
        }

        boolean ok() {
            return status == OK;
        }
    }

    private DacVolume() {}

    private static native int[] nativeProbe(int fd);

    private static native int[] nativeSetVolume(int fd, int value);

    /** Reads the DAC's volume range and current volume. Sound drops out for about a second. */
    static Result probe(UsbManager usb, UsbDevice device) {
        return withConnection(usb, device, fd -> new Result(nativeProbe(fd)));
    }

    /** Sets the DAC's volume (clamped to its range). Sound drops out for about a second. */
    static Result set(UsbManager usb, UsbDevice device, int value) {
        return withConnection(usb, device, fd -> new Result(nativeSetVolume(fd, value)));
    }

    private interface FdOp {
        Result run(int fd);
    }

    private static synchronized Result withConnection(UsbManager usb, UsbDevice device, FdOp op) {
        UsbDeviceConnection conn = usb.openDevice(device);
        if (conn == null) return new Result(ERR_OPEN);
        try {
            return op.run(conn.getFileDescriptor());
        } finally {
            conn.close();
        }
    }

    static boolean isAudioDevice(UsbDevice d) {
        if (d.getDeviceClass() == UsbConstants.USB_CLASS_AUDIO) return true;
        for (int i = 0; i < d.getInterfaceCount(); i++)
            if (d.getInterface(i).getInterfaceClass() == UsbConstants.USB_CLASS_AUDIO) return true;
        return false;
    }

    static String describe(int status) {
        switch (status) {
            case OK: return "OK";
            case ERR_OPEN: return "Couldn't open the USB device.";
            case ERR_NO_AUDIO_CONTROL: return "This doesn't look like a USB audio device.";
            case ERR_NO_VOLUME: return "This DAC has no hardware volume control.";
            case ERR_CLAIM: return "Couldn't take over the DAC's control interface.";
            case ERR_READ_RANGE: return "The DAC didn't report its volume range.";
            case ERR_WRITE: return "The DAC rejected the new volume.";
            default: return "Unknown error " + status;
        }
    }

    static float toDb(int v) {
        return v / 256f;
    }

    static int fromDb(float db) {
        return Math.round(db * 256f);
    }

    static String formatDb(float db) {
        float rounded = Math.round(db * 10f) / 10f;
        String s = rounded == Math.round(rounded)
                ? String.valueOf(Math.round(rounded))
                : String.valueOf(rounded);
        if (s.startsWith("-")) s = "−" + s.substring(1);  // typographic minus
        return s + " dB";
    }
}
