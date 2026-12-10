package org.pyrowave.usbdisplay;

import android.os.Process;
import android.util.Log;
import android.view.Surface;

import java.io.BufferedInputStream;
import java.io.Closeable;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

final class Receiver implements Runnable {
    static final String WAITING = "等待主机连接\n请在电脑上通过 USB 或无线 ADB 启动发送端";
    private static final String TAG = "UsbDisplay";
    private static final int SOCKET_RX_BUF_BYTES = 1024 * 1024;
    private static final int STREAM_BUF_BYTES = 262144;
    private static final int IO_TIMEOUT_MS = 15000;
    private static final long TELEMETRY_WINDOW_NS = 500_000_000L;
    private static final int PIPELINE_SLOTS = 2;

    interface Listener {
        void update(Receiver receiver, String status, int width, int height, boolean gpuPath, boolean hdr);
    }

    private static final class FrameSlot {
        byte[] data = new byte[0];
        int length = 0;
        boolean eof = false;
    }

    private final Surface surface;
    private final Listener listener;
    private volatile ControlServer controlServer;
    private final CountDownLatch done = new CountDownLatch(1);
    private final Object decoderLock = new Object();
    private long activeDecoder;
    private volatile boolean stopped;
    private volatile boolean listening;
    private ServerSocket server;
    private Socket client;

    Receiver(Surface surface, Listener listener, ControlServer controlServer) {
        this.surface = surface;
        this.listener = listener;
        this.controlServer = controlServer;
    }

    boolean isListening() {
        return listening && !stopped;
    }

    void setControlServer(ControlServer controlServer) {
        this.controlServer = controlServer;
    }

    /** Closes only the active client socket (keeping the listening port bound) to flush half-open connections. */
    synchronized void resetClient() {
        closeSocket(client);
    }

    synchronized void stop() {
        stopped = true;
        listening = false;
        closeSocket(client);
        closeSocket(server);
    }

    void onSurfaceChanged() {
        synchronized (decoderLock) {
            if (activeDecoder != 0) Decoder.notifySurfaceChanged(activeDecoder);
        }
    }

    void setColorConfig(int gamut, int gamma, int hdrMaxNits) {
        synchronized (decoderLock) {
            Decoder.setColorConfig(activeDecoder, gamut, gamma, hdrMaxNits);
        }
    }

    void awaitStopped(long timeoutMs) {
        try {
            done.await(timeoutMs, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private static void closeSocket(Closeable socket) {
        if (socket != null) {
            try { socket.close(); } catch (IOException e) { Log.d(TAG, "close", e); }
        }
    }

    @Override public void run() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY);
        try (ServerSocket socket = new ServerSocket()) {
            synchronized (this) {
                if (stopped) return;
                socket.setReuseAddress(true);
                socket.bind(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), Wire.PORT), 1);
                server = socket;
                listening = true;
            }
            listener.update(this, WAITING, 0, 0, true, false);
            while (!stopped) {
                try (Socket peer = socket.accept()) {
                    synchronized (this) {
                        if (stopped) return;
                        client = peer;
                    }
                    try {
                        stream(peer);
                        if (!stopped) listener.update(this, WAITING, 0, 0, true, false);
                    } catch (IOException | LinkageError e) {
                        if (!stopped) report("连接已结束", e);
                    } finally {
                        synchronized (this) { client = null; }
                    }
                }
            }
        } catch (IOException e) {
            if (!stopped) report("无法监听 USB 端口", e);
        } finally {
            listening = false;
            done.countDown();
        }
        // Note: SurfaceView owns its Surface lifecycle; do not call surface.release() here.
    }

    private void report(String title, Throwable error) {
        Log.w(TAG, title, error);
        String message = error instanceof EOFException ? "收到的数据不完整" : error.getMessage();
        listener.update(this, title + "\n" + (message != null ? message : error.getClass().getSimpleName()), 0, 0, true, false);
    }

    private void stream(Socket peer) throws IOException {
        peer.setTcpNoDelay(true);
        peer.setReceiveBufferSize(SOCKET_RX_BUF_BYTES);
        peer.setSoTimeout(IO_TIMEOUT_MS);
        DataInputStream in = new DataInputStream(new BufferedInputStream(peer.getInputStream(), STREAM_BUF_BYTES));
        OutputStream out = peer.getOutputStream();

        byte[] sequence = Wire.readSequence(in);
        int width = Wire.dimension(sequence, 0);
        int height = Wire.dimension(sequence, 2);
        boolean hdr = (sequence[5] & 255) == 1;
        listener.update(this, "正在打开解码器", width, height, true, hdr);

        long decoder = Decoder.open(surface, sequence);
        if (decoder == 0) throw new IOException("无法打开解码器");
        boolean gpuPath = Decoder.isGpuPath(decoder);
        synchronized (decoderLock) { activeDecoder = decoder; }
        if (!gpuPath) {
            listener.update(this, "正在打开解码器", width, height, false, hdr);
        }

        // 2-slot pipelined reader -> decoder queue so USB transfer overlaps with GPU decode/present.
        final ArrayBlockingQueue<FrameSlot> freePool = new ArrayBlockingQueue<>(PIPELINE_SLOTS + 1);
        final ArrayBlockingQueue<FrameSlot> readyQueue = new ArrayBlockingQueue<>(PIPELINE_SLOTS + 1);
        for (int i = 0; i < PIPELINE_SLOTS; i++) {
            freePool.add(new FrameSlot());
        }
        final FrameSlot eofSentinel = new FrameSlot();
        eofSentinel.eof = true;
        final AtomicReference<IOException> readerError = new AtomicReference<>();

        Thread reader = new Thread(() -> {
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY);
            try {
                while (!stopped) {
                    FrameSlot slot = freePool.take();
                    peer.setSoTimeout(0);
                    int firstByte = in.read();
                    if (firstByte < 0) break;
                    peer.setSoTimeout(IO_TIMEOUT_MS);
                    int length = Wire.frameLength(in, firstByte);
                    if (slot.data.length < length) {
                        slot.data = new byte[Math.min(Wire.FRAME_LIMIT, Math.max(length, slot.data.length * 2))];
                    }
                    in.readFully(slot.data, 0, length);
                    slot.length = length;
                    readyQueue.put(slot);
                }
            } catch (IOException e) {
                readerError.set(e);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            } finally {
                try {
                    readyQueue.put(eofSentinel);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            }
        }, "usb-display-reader");
        reader.start();

        try {
            boolean first = true;
            long windowStartNs = System.nanoTime();
            long windowDecodeNs = 0;
            int windowFrames = 0;
            while (!stopped) {
                FrameSlot slot;
                try {
                    slot = readyQueue.take();
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    break;
                }
                if (slot.eof) break;

                long t0 = System.nanoTime();
                Decoder.draw(decoder, slot.data, slot.length);
                long t1 = System.nanoTime();
                long decodeNs = Math.max(0L, t1 - t0);
                out.write(Wire.PRESENTED);

                windowDecodeNs += decodeNs;
                windowFrames++;
                long elapsedNs = t1 - windowStartNs;
                if (elapsedNs >= TELEMETRY_WINDOW_NS && windowFrames > 0) {
                    ControlServer cs = this.controlServer;
                    if (cs != null) {
                        int decAvgUs = (int) Math.min(Integer.MAX_VALUE, (windowDecodeNs / windowFrames) / 1000L);
                        int decLastUs = (int) Math.min(Integer.MAX_VALUE, decodeNs / 1000L);
                        int decFpsX10 = (int) Math.min(65535L, Math.round((windowFrames * 10_000_000_000.0) / elapsedNs));
                        int decLoadPctX10 = (int) Math.min(1000L, Math.round((windowDecodeNs * 1000.0) / elapsedNs));
                        cs.sendTelemetry(decAvgUs, decLastUs, decFpsX10, decLoadPctX10);
                    }
                    windowStartNs = t1;
                    windowDecodeNs = 0;
                    windowFrames = 0;
                }

                if (first) {
                    listener.update(this, "", width, height, gpuPath, hdr);
                    first = false;
                }
                freePool.put(slot);
            }
            IOException err = readerError.get();
            if (err != null && !stopped) throw err;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        } finally {
            closeSocket(peer);
            reader.interrupt();
            try { reader.join(2000); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            synchronized (decoderLock) { activeDecoder = 0; }
            Decoder.close(decoder);
        }
    }
}
