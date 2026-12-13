package org.pyrowave.usbdisplay;

import android.util.Log;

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
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.TimeUnit;

/**
 * Bidirectional PWC1 control, input backchannel, benchmark and telemetry server on 127.0.0.1:47102.
 * All outbound sends are queued to a dedicated per-connection writer thread so callers on the
 * Android UI thread (input events) or video thread (telemetry) never block or perform network I/O.
 */
final class ControlServer implements Runnable {
    static final int PORT = Wire.PORT + 2; // 47102
    private static final String TAG = "UsbDisplay";
    private static final int MAGIC_PWC1 = 0x50574331; // "PWC1"
    private static final int IO_TIMEOUT_MS = 15000;
    private static final int SEND_QUEUE_CAPACITY = 256;
    private static final int DEFAULT_HDR_MAX_NITS = 800;

    // PC -> Android
    private static final int MSG_SET_ORIENTATION = 0x01;
    private static final int MSG_SET_INPUT_MASK = 0x02;
    private static final int MSG_DECODE_BENCH_REQ = 0x03;
    private static final int MSG_SET_EXCLUSIVE_MODE = 0x04;
    private static final int MSG_SET_COLOR_CONFIG = 0x05;
    private static final int MSG_SET_AUDIO_BUFFER = 0x06;
    private static final int MSG_LINK_BENCH_CTRL = 0x07;
    private static final int MSG_LINK_BENCH_DATA = 0x08;
    private static final int MSG_SET_SESSION_MODE = 0x09;

    // Android -> PC
    private static final int MSG_TELEMETRY = 0x81;
    private static final int MSG_INPUT_EVENT = 0x82;
    private static final int MSG_DECODE_BENCH_RESULT = 0x83;
    private static final int MSG_RECONNECT_REQUEST = 0x84;
    private static final int MSG_LINK_BENCH_RESULT = 0x85;

    private static final int LINK_BENCH_PHASE_PING = 0;
    private static final int LINK_BENCH_PHASE_MARK = 1;
    private static final int LINK_BENCH_PHASE_END = 2;

    static final int INPUT_TOUCH = 0x01;
    static final int INPUT_STYLUS = 0x02;
    static final int INPUT_KEYBOARD = 0x04;
    static final int INPUT_MOUSE = 0x08;
    static final int INPUT_GAMEPAD = 0x10;

    interface Listener {
        void onSetOrientation(int mode);
        void onSetExclusiveMode(int mode);
        void onSetColorConfig(int gamut, int gamma, int hdrMaxNits);
        void onSetAudioBufferMs(int bufferMs);
        void onSetSessionMode(int sessionMode);
        void onControlStateChanged(boolean connected);
    }

    private volatile Listener listener;
    private volatile boolean stopped;
    private volatile int inputMask;
    private volatile ArrayBlockingQueue<byte[]> activeQueue;
    private ServerSocket server;
    private Socket client;

    ControlServer(Listener listener) {
        this.listener = listener;
    }

    void setListener(Listener listener) {
        this.listener = listener;
    }

    synchronized void resetClient() {
        closeQuietly(client);
    }

    int getInputMask() {
        return inputMask;
    }

    boolean isConnected() {
        return activeQueue != null && !stopped;
    }

    synchronized void stop() {
        stopped = true;
        inputMask = 0;
        ArrayBlockingQueue<byte[]> q = activeQueue;
        activeQueue = null;
        if (q != null) q.clear();
        closeQuietly(client);
        closeQuietly(server);
    }

    private static void closeQuietly(Closeable c) {
        if (c != null) {
            try { c.close(); } catch (IOException ignored) {}
        }
    }

    private static byte[] buildFrame(int msgType, byte[] payload, int offset, int length) {
        byte[] frame = new byte[5 + length];
        frame[0] = (byte) (msgType & 0xFF);
        frame[1] = (byte) ((length >>> 24) & 0xFF);
        frame[2] = (byte) ((length >>> 16) & 0xFF);
        frame[3] = (byte) ((length >>> 8) & 0xFF);
        frame[4] = (byte) (length & 0xFF);
        if (length > 0) {
            System.arraycopy(payload, offset, frame, 5, length);
        }
        return frame;
    }

    private void enqueueDropOldest(byte[] frame) {
        ArrayBlockingQueue<byte[]> q = activeQueue;
        if (q == null) return;
        if (!q.offer(frame)) {
            q.poll();
            q.offer(frame);
        }
    }

    private void enqueueReliable(byte[] frame) {
        ArrayBlockingQueue<byte[]> q = activeQueue;
        if (q == null || stopped) return;
        try {
            if (!q.offer(frame, 1000, TimeUnit.MILLISECONDS)) {
                q.poll();
                q.offer(frame);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    void sendTelemetry(int decAvgUs, int decLastUs, int decFpsX10, int decLoadPctX10) {
        if (activeQueue == null) return;
        ByteBuffer buf = ByteBuffer.allocate(12).order(ByteOrder.BIG_ENDIAN);
        buf.putInt(Math.max(0, decAvgUs));
        buf.putInt(Math.max(0, decLastUs));
        buf.putShort((short) (Math.max(0, Math.min(65535, decFpsX10)) & 0xFFFF));
        buf.putShort((short) (Math.max(0, Math.min(65535, decLoadPctX10)) & 0xFFFF));
        enqueueDropOldest(buildFrame(MSG_TELEMETRY, buf.array(), 0, 12));
    }

    void sendInputEvent(byte[] payload) {
        if (payload == null || payload.length == 0 || activeQueue == null) return;
        enqueueDropOldest(buildFrame(MSG_INPUT_EVENT, payload, 0, payload.length));
    }

    void sendReliableInputEvent(byte[] payload) {
        if (payload == null || payload.length == 0 || activeQueue == null) return;
        enqueueReliable(buildFrame(MSG_INPUT_EVENT, payload, 0, payload.length));
    }

    boolean sendReconnectRequest() {
        if (activeQueue == null || stopped) return false;
        enqueueDropOldest(buildFrame(MSG_RECONNECT_REQUEST, new byte[0], 0, 0));
        return true;
    }

    @Override public void run() {
        try (ServerSocket socket = new ServerSocket()) {
            synchronized (this) {
                if (stopped) return;
                socket.setReuseAddress(true);
                socket.bind(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), PORT), 1);
                server = socket;
            }
            Log.i(TAG, "ControlServer listening on 127.0.0.1:" + PORT);
            while (!stopped) {
                try (Socket peer = socket.accept()) {
                    synchronized (this) {
                        if (stopped) return;
                        client = peer;
                    }
                    try {
                        serve(peer);
                    } catch (Throwable e) {
                        if (!stopped && !(e instanceof EOFException)) {
                            Log.w(TAG, "控制通道结束: " + e.getClass().getSimpleName() + ": " + e.getMessage());
                        }
                    } finally {
                        inputMask = 0;
                        activeQueue = null;
                        if (!stopped && listener != null) listener.onSetExclusiveMode(0);
                        synchronized (this) { client = null; }
                    }
                }
            }
        } catch (Throwable e) {
            if (!stopped) Log.w(TAG, "无法监听控制端口 " + PORT, e);
        }
    }

    private void serve(Socket peer) throws IOException {
        peer.setTcpNoDelay(true);
        try {
            peer.setReceiveBufferSize(1024 * 1024);
        } catch (IOException ignored) {}
        peer.setSoTimeout(IO_TIMEOUT_MS);
        DataInputStream in = new DataInputStream(new BufferedInputStream(peer.getInputStream(), 262144));
        OutputStream out = peer.getOutputStream();

        if (in.readInt() != MAGIC_PWC1) {
            throw new IOException("控制头应为 PWC1");
        }
        Log.i(TAG, "ControlServer client connected (PWC1)");
        Listener lConn = listener;
        if (lConn != null) lConn.onControlStateChanged(true);

        final byte[] benchDrainBuf = new byte[65536];
        long linkBenchStartNs = 0L;
        long linkBenchBytes = 0L;
        boolean linkBenchCounting = false;

        final ArrayBlockingQueue<byte[]> sendQueue = new ArrayBlockingQueue<>(SEND_QUEUE_CAPACITY);
        final byte[] stopSentinel = new byte[0];
        activeQueue = sendQueue;

        Thread writer = new Thread(() -> {
            try {
                while (!stopped) {
                    byte[] frame = sendQueue.take();
                    if (frame == stopSentinel) break;
                    out.write(frame);
                    out.flush();
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            } catch (IOException e) {
                if (!stopped) {
                    Log.d(TAG, "ControlServer writer closed: " + e.getMessage());
                }
                closeQuietly(peer);
            } finally {
                if (activeQueue == sendQueue) {
                    activeQueue = null;
                }
                sendQueue.clear();
            }
        }, "usb-display-ctrl-tx");
        writer.start();

        try {
            while (!stopped) {
                peer.setSoTimeout(0);
                int msgType = in.read();
                if (msgType < 0) break;
                peer.setSoTimeout(IO_TIMEOUT_MS);
                int payloadLen = in.readInt();
                if (payloadLen < 0 || payloadLen > Wire.FRAME_LIMIT) {
                    throw new IOException("PWC1 消息长度无效: " + payloadLen);
                }
                if (msgType == MSG_LINK_BENCH_DATA) {
                    // Zero-allocation wire drain for multi-gigabit ADB link throughput measurement.
                    int remaining = payloadLen;
                    while (remaining > 0) {
                        int chunk = Math.min(remaining, benchDrainBuf.length);
                        in.readFully(benchDrainBuf, 0, chunk);
                        remaining -= chunk;
                    }
                    if (linkBenchCounting) {
                        linkBenchBytes += 5L + payloadLen;
                    }
                    continue;
                }
                byte[] payload = new byte[payloadLen];
                if (payloadLen > 0) {
                    in.readFully(payload);
                }
                if (msgType == MSG_LINK_BENCH_CTRL) {
                    int phase = payload.length >= 1 ? (payload[0] & 0xFF) : LINK_BENCH_PHASE_PING;
                    if (phase == LINK_BENCH_PHASE_PING) {
                        linkBenchCounting = false;
                        linkBenchBytes = 0L;
                        linkBenchStartNs = 0L;
                        sendLinkBenchResult(LINK_BENCH_PHASE_PING, 0L, 0L);
                    } else if (phase == LINK_BENCH_PHASE_MARK) {
                        linkBenchBytes = 0L;
                        linkBenchStartNs = System.nanoTime();
                        linkBenchCounting = true;
                    } else if (phase == LINK_BENCH_PHASE_END) {
                        long elapsedUs = linkBenchCounting && linkBenchStartNs > 0L
                                ? Math.max(1L, (System.nanoTime() - linkBenchStartNs) / 1000L)
                                : 1L;
                        long measuredBytes = linkBenchBytes;
                        linkBenchCounting = false;
                        sendLinkBenchResult(LINK_BENCH_PHASE_END, measuredBytes, elapsedUs);
                    }
                    continue;
                }
                handleMessage(msgType, payload);
            }
        } finally {
            if (activeQueue == sendQueue) {
                activeQueue = null;
            }
            sendQueue.clear();
            sendQueue.offer(stopSentinel);
            writer.interrupt();
            try { writer.join(1000); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            Listener lDisc = listener;
            if (lDisc != null) lDisc.onControlStateChanged(false);
        }
    }

    private void sendLinkBenchResult(int phase, long bytesReceived, long elapsedUs) {
        if (stopped) return;
        ByteBuffer resp = ByteBuffer.allocate(17).order(ByteOrder.BIG_ENDIAN);
        resp.put((byte) (phase & 0xFF));
        resp.putLong(Math.max(0L, bytesReceived));
        resp.putLong(Math.max(0L, elapsedUs));
        enqueueReliable(buildFrame(MSG_LINK_BENCH_RESULT, resp.array(), 0, 17));
    }

    private void handleMessage(int msgType, byte[] payload) {
        switch (msgType) {
            case MSG_SET_ORIENTATION: {
                if (payload.length != 1) {
                    Log.w(TAG, "SET_ORIENTATION invalid length: " + payload.length);
                    return;
                }
                int mode = payload[0] & 0xFF;
                if (mode <= 4 && listener != null) {
                    listener.onSetOrientation(mode);
                }
                break;
            }
            case MSG_SET_INPUT_MASK: {
                if (payload.length != 1) {
                    Log.w(TAG, "SET_INPUT_MASK invalid length: " + payload.length);
                    return;
                }
                inputMask = payload[0] & 0xFF;
                Log.i(TAG, "Updated inputMask=0x" + Integer.toHexString(inputMask));
                break;
            }
            case MSG_DECODE_BENCH_REQ: {
                handleBenchmarkRequest(payload);
                break;
            }
            case MSG_SET_EXCLUSIVE_MODE: {
                if (payload.length != 1) {
                    Log.w(TAG, "SET_EXCLUSIVE_MODE invalid length: " + payload.length);
                    return;
                }
                int mode = payload[0] & 0xFF;
                if (mode <= 2) {
                    Log.i(TAG, "Updated exclusiveMode=" + mode);
                    if (listener != null) listener.onSetExclusiveMode(mode);
                }
                break;
            }
            case MSG_SET_COLOR_CONFIG: {
                if (payload.length != 4) {
                    Log.w(TAG, "SET_COLOR_CONFIG invalid length: " + payload.length);
                    return;
                }
                int gamut = payload[0] & 0xFF;
                int gamma = payload[1] & 0xFF;
                int hdrMaxNits = ((payload[2] & 0xFF) << 8) | (payload[3] & 0xFF);
                if (hdrMaxNits <= 0) hdrMaxNits = DEFAULT_HDR_MAX_NITS;
                Log.i(TAG, "Updated colorConfig: gamut=" + gamut
                        + " gamma=" + gamma + " hdrMaxNits=" + hdrMaxNits);
                if (listener != null) listener.onSetColorConfig(gamut, gamma, hdrMaxNits);
                break;
            }
            case MSG_SET_AUDIO_BUFFER: {
                if (payload.length != 2) {
                    Log.w(TAG, "SET_AUDIO_BUFFER invalid length: " + payload.length);
                    return;
                }
                int bufferMs = ((payload[0] & 0xFF) << 8) | (payload[1] & 0xFF);
                if (bufferMs < 15) bufferMs = 15;
                if (bufferMs > 200) bufferMs = 200;
                Log.i(TAG, "Updated audioBufferMs=" + bufferMs);
                Listener l = listener;
                if (l != null) l.onSetAudioBufferMs(bufferMs);
                break;
            }
            case MSG_SET_SESSION_MODE: {
                if (payload.length != 1) {
                    Log.w(TAG, "SET_SESSION_MODE invalid length: " + payload.length);
                    return;
                }
                int mode = payload[0] & 0xFF;
                if (mode <= 2) {
                    Log.i(TAG, "Updated sessionMode=" + mode);
                    Listener l = listener;
                    if (l != null) l.onSetSessionMode(mode);
                }
                break;
            }
            default:
                Log.w(TAG, "Unknown PWC1 message type: 0x" + Integer.toHexString(msgType));
                break;
        }
    }

    private void handleBenchmarkRequest(byte[] payload) {
        long ok = 0, framesDecoded = 0, elapsedMs = 0, avgDecodeUs = 0, p95DecodeUs = 0;
        if (payload.length >= 14) {
            ByteBuffer bb = ByteBuffer.wrap(payload).order(ByteOrder.BIG_ENDIAN);
            int width = bb.getShort() & 0xFFFF;
            int height = bb.getShort() & 0xFFFF;
            int targetFps = bb.getShort() & 0xFFFF;
            int chroma = bb.get() & 0xFF;
            int hdr = bb.get() & 0xFF;
            int durationMs = bb.getShort() & 0xFFFF;
            int frameBytes = bb.getInt();
            if (frameBytes >= 12 && frameBytes <= Wire.FRAME_LIMIT && payload.length == 14 + frameBytes) {
                byte[] frameBody = new byte[frameBytes];
                System.arraycopy(payload, 14, frameBody, 0, frameBytes);
                Log.i(TAG, "Running decode benchmark: " + width + "x" + height
                        + " @" + targetFps + "fps chroma=" + chroma + " hdr=" + hdr
                        + " dur=" + durationMs + "ms body=" + frameBytes + "B");
                try {
                    long[] res = Decoder.benchmarkFrame(width, height, chroma, hdr, frameBody, durationMs);
                    if (res != null && res.length >= 5) {
                        ok = res[0];
                        framesDecoded = res[1];
                        elapsedMs = res[2];
                        avgDecodeUs = res[3];
                        p95DecodeUs = res[4];
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "Decode benchmark failed", t);
                }
            } else {
                Log.w(TAG, "DECODE_BENCH_REQ invalid frameBytes=" + frameBytes + " payload=" + payload.length);
            }
        }

        if (stopped) return;
        ByteBuffer resp = ByteBuffer.allocate(15).order(ByteOrder.BIG_ENDIAN);
        resp.put((byte) (ok != 0 ? 1 : 0));
        resp.putShort((short) (Math.max(0L, Math.min(65535L, framesDecoded)) & 0xFFFF));
        resp.putInt((int) (elapsedMs & 0xFFFFFFFFL));
        resp.putInt((int) (avgDecodeUs & 0xFFFFFFFFL));
        resp.putInt((int) (p95DecodeUs & 0xFFFFFFFFL));
        enqueueReliable(buildFrame(MSG_DECODE_BENCH_RESULT, resp.array(), 0, 15));
    }
}
