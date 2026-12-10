package org.pyrowave.usbdisplay;

import java.io.DataInputStream;
import java.io.IOException;

/** PWD1 wire format. Keep these limits in sync with PROTOCOL.md and native code. */
final class Wire {
    static final int PORT = 47100;
    static final int FRAME_LIMIT = 16 * 1024 * 1024;
    static final int PRESENTED = 1; // queued to the Android surface

    static byte[] readSequence(DataInputStream in) throws IOException {
        if (in.readInt() != 0x50574431) throw new IOException("连接头应为 PWD1");
        byte[] sequence = new byte[8];
        in.readFully(sequence);
        int width = dimension(sequence, 0);
        int height = dimension(sequence, 2);
        int chroma = sequence[4] & 255;
        if (width < 16 || height < 16 || width > 4096 || height > 4096 || width * height > 3840 * 2160) {
            throw new IOException("画面尺寸超出范围 " + width + "×" + height);
        }
        if (chroma > 1 || (chroma == 0 && (width % 2 != 0 || height % 2 != 0))) {
            throw new IOException("色度格式或尺寸无效");
        }
        int colorMode = sequence[5] & 255;
        if (colorMode > 1 || (sequence[6] | sequence[7]) != 0) throw new IOException("不支持的 PWD1 扩展");
        return sequence;
    }

    static int dimension(byte[] sequence, int offset) {
        return ((sequence[offset] & 255) << 8) | (sequence[offset + 1] & 255);
    }

    static int frameLength(DataInputStream in, int firstByte) throws IOException {
        int size = firstByte << 24 | in.readUnsignedByte() << 16 | in.readUnsignedShort();
        if (size < 12 || size > FRAME_LIMIT) throw new IOException("帧长度超出范围");
        return size;
    }

    private Wire() {}
}
