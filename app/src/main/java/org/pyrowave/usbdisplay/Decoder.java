package org.pyrowave.usbdisplay;

import android.view.Surface;
import java.io.IOException;

final class Decoder {
    static { System.loadLibrary("usbdisplay"); }
    static native long open(Surface surface, byte[] sequence) throws IOException;
    static native boolean isGpuPath(long handle);
    static native void notifySurfaceChanged(long handle);
    static native void setColorConfig(long handle, int gamut, int gamma, int hdrMaxNits);
    static native String queryDeviceInfo(Surface surface);
    static native void draw(long handle, byte[] packetData, int length) throws IOException;
    static native long[] benchmarkFrame(int width, int height, int chroma, int colorMode, byte[] frameBody, int durationMs);
    static native void close(long handle);
    private Decoder() {}
}
