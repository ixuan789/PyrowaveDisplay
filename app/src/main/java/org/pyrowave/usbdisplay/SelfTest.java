package org.pyrowave.usbdisplay;

import android.content.res.AssetManager;
import java.io.BufferedInputStream;
import java.io.Closeable;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;

/** Plays the bundled clip through the same listener as the Windows sender. */
final class SelfTest implements Closeable {
    private final Socket socket = new Socket();

    void play(AssetManager assets) throws IOException, InterruptedException {
        socket.connect(new InetSocketAddress("127.0.0.1", Wire.PORT), 2500);
        socket.setSoTimeout(15000);
        socket.setTcpNoDelay(true);
        try (DataInputStream clip = new DataInputStream(new BufferedInputStream(assets.open("color-bars.pwd")))) {
            byte[] header = new byte[12];
            clip.readFully(header);
            OutputStream out = socket.getOutputStream();
            out.write(header);
            byte[] frame = new byte[0];
            clip.mark(512 * 1024);
            for (int repeat = 0; repeat < 3; repeat++) {
                int first;
                while ((first = clip.read()) != -1) {
                    int length = Wire.frameLength(clip, first);
                    if (frame.length < length + 4) frame = new byte[length + 4];
                    frame[0] = (byte)(length >>> 24);
                    frame[1] = (byte)(length >>> 16);
                    frame[2] = (byte)(length >>> 8);
                    frame[3] = (byte)length;
                    clip.readFully(frame, 4, length);
                    out.write(frame, 0, length + 4);
                    if (socket.getInputStream().read() != Wire.PRESENTED) throw new IOException("未收到画面回执");
                    Thread.sleep(125);
                }
                clip.reset();
            }
        }
    }

    @Override public void close() throws IOException { socket.close(); }
}
