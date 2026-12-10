package org.pyrowave.usbdisplay;

import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Translates Android touch, stylus, mouse, captured-pointer, keyboard, and gamepad events
 * into PWC1 MSG_INPUT_EVENT payloads.
 */
final class InputDispatcher {
    private static final byte EVENT_TOUCH = 0x01;
    private static final byte EVENT_STYLUS = 0x02;
    private static final byte EVENT_KEYBOARD = 0x03;
    private static final byte EVENT_MOUSE = 0x04;
    private static final byte EVENT_GAMEPAD = 0x05;

    private static final int MOUSE_ACT_REL_MOVE = 0;
    private static final int MOUSE_ACT_ABS_MOVE = 1;
    private static final int MOUSE_ACT_BTN_DOWN = 2;
    private static final int MOUSE_ACT_BTN_UP = 3;
    private static final int MOUSE_ACT_SCROLL = 4;

    private static final int[] ANDROID_MOUSE_BUTTONS = {
            MotionEvent.BUTTON_PRIMARY,
            MotionEvent.BUTTON_SECONDARY,
            MotionEvent.BUTTON_TERTIARY,
            MotionEvent.BUTTON_BACK,
            MotionEvent.BUTTON_FORWARD
    };

    interface Host {
        boolean isStreaming();
        ControlServer getControlServer();
        int getExclusiveMode();
        boolean isLayer1Capable();
        void onToggleLayer1Exclusive();
        int getVideoWidth();
        int getVideoHeight();
        boolean isGpuPath();
    }

    private final View targetView;
    private final Host host;
    private int lastMouseButtons;
    private int gamepadButtons;
    private short gpLx, gpLy, gpRx, gpRy;
    private int gpLt, gpRt;

    InputDispatcher(View targetView, Host host) {
        this.targetView = targetView;
        this.host = host;
    }

    void resetState() {
        lastMouseButtons = 0;
        gamepadButtons = 0;
        gpLx = 0;
        gpLy = 0;
        gpRx = 0;
        gpRy = 0;
        gpLt = 0;
        gpRt = 0;
    }

    private boolean isJavaMouseKeyboardAllowed() {
        // In Layer 2 (kernel evdev), pw-input-grab handles kb/mouse directly -> suppress Java path.
        // When user explicitly paused Layer 1 (exclusiveMode == 0 && layer1Capable), let Android handle kb/mouse normally.
        int mode = host.getExclusiveMode();
        if (mode == 2) return false;
        if (mode == 0 && host.isLayer1Capable()) return false;
        return true;
    }

    private static float clamp01(float v) {
        return v < 0f ? 0f : (v > 1f ? 1f : v);
    }

    private static float clampRange(float v, float min, float max) {
        return v < min ? min : (v > max ? max : v);
    }

    private float normX(float x) {
        int sw = targetView.getWidth();
        int sh = targetView.getHeight();
        if (sw <= 0 || sh <= 0) return 0f;
        int vwSrc = host.getVideoWidth();
        int vhSrc = host.getVideoHeight();
        if (!host.isGpuPath() || vwSrc <= 0 || vhSrc <= 0 || (sw == vwSrc && sh == vhSrc)) {
            return clamp01(x / sw);
        }
        float scale = Math.min((float) sw / vwSrc, (float) sh / vhSrc);
        float vw = (float) Math.floor(vwSrc * scale + 0.5f);
        float ox = (float) Math.floor((sw - vw) * 0.5f);
        return vw > 0f ? clamp01((x - ox) / vw) : 0f;
    }

    private float normY(float y) {
        int sw = targetView.getWidth();
        int sh = targetView.getHeight();
        if (sw <= 0 || sh <= 0) return 0f;
        int vwSrc = host.getVideoWidth();
        int vhSrc = host.getVideoHeight();
        if (!host.isGpuPath() || vwSrc <= 0 || vhSrc <= 0 || (sw == vwSrc && sh == vhSrc)) {
            return clamp01(y / sh);
        }
        float scale = Math.min((float) sw / vwSrc, (float) sh / vhSrc);
        float vh = (float) Math.floor(vhSrc * scale + 0.5f);
        float oy = (float) Math.floor((sh - vh) * 0.5f);
        return vh > 0f ? clamp01((y - oy) / vh) : 0f;
    }

    private static boolean isStylusTool(int toolType) {
        return toolType == MotionEvent.TOOL_TYPE_STYLUS || toolType == MotionEvent.TOOL_TYPE_ERASER;
    }

    private static boolean isMouseEvent(MotionEvent event, int toolType) {
        if (toolType == MotionEvent.TOOL_TYPE_MOUSE) return true;
        return event.isFromSource(InputDevice.SOURCE_MOUSE)
                || event.isFromSource(InputDevice.SOURCE_MOUSE_RELATIVE)
                || event.isFromSource(InputDevice.SOURCE_TOUCHPAD);
    }

    private static int mapMouseButton(int androidButton) {
        switch (androidButton) {
            case MotionEvent.BUTTON_PRIMARY: return 1;
            case MotionEvent.BUTTON_SECONDARY: return 2;
            case MotionEvent.BUTTON_TERTIARY: return 3;
            case MotionEvent.BUTTON_BACK: return 4;
            case MotionEvent.BUTTON_FORWARD: return 5;
            default: return 0;
        }
    }

    private void sendStylusEvent(ControlServer cs, MotionEvent event, int action, int pointerIndex) {
        int toolType = event.getToolType(pointerIndex);
        int btnState = event.getButtonState();
        int buttons = 0;
        if ((btnState & (MotionEvent.BUTTON_STYLUS_PRIMARY | MotionEvent.BUTTON_SECONDARY)) != 0) {
            buttons |= 0x01;
        }
        if (toolType == MotionEvent.TOOL_TYPE_ERASER || (btnState & MotionEvent.BUTTON_STYLUS_SECONDARY) != 0) {
            buttons |= 0x02;
        }
        double tiltRad = event.getAxisValue(MotionEvent.AXIS_TILT, pointerIndex);
        double orientRad = event.getAxisValue(MotionEvent.AXIS_ORIENTATION, pointerIndex);
        float tiltX = clampRange((float) Math.toDegrees(Math.sin(orientRad) * tiltRad), -90f, 90f);
        float tiltY = clampRange((float) Math.toDegrees(-Math.cos(orientRad) * tiltRad), -90f, 90f);

        ByteBuffer bb = ByteBuffer.allocate(23).order(ByteOrder.BIG_ENDIAN);
        bb.put(EVENT_STYLUS);
        bb.put((byte) (action & 0xFF));
        bb.put((byte) (buttons & 0xFF));
        bb.putFloat(normX(event.getX(pointerIndex)));
        bb.putFloat(normY(event.getY(pointerIndex)));
        bb.putFloat(clamp01(event.getPressure(pointerIndex)));
        bb.putFloat(tiltX);
        bb.putFloat(tiltY);
        if (action == 0 || action == 2 || action == 3 || action == 5) {
            cs.sendReliableInputEvent(bb.array());
        } else {
            cs.sendInputEvent(bb.array());
        }
    }

    private void sendMouseEvent(ControlServer cs, int action, int button, float xOrDx, float yOrDy, float scrollV, float scrollH) {
        ByteBuffer bb = ByteBuffer.allocate(19).order(ByteOrder.BIG_ENDIAN);
        bb.put(EVENT_MOUSE);
        bb.put((byte) (action & 0xFF));
        bb.put((byte) (button & 0xFF));
        bb.putFloat(xOrDx);
        bb.putFloat(yOrDy);
        bb.putFloat(scrollV);
        bb.putFloat(scrollH);
        if (action == MOUSE_ACT_BTN_DOWN || action == MOUSE_ACT_BTN_UP) {
            cs.sendReliableInputEvent(bb.array());
        } else {
            cs.sendInputEvent(bb.array());
        }
    }

    private void syncMouseButtons(ControlServer cs, MotionEvent event, boolean relative) {
        int cur = event.getButtonState();
        int diff = cur ^ lastMouseButtons;
        if (diff == 0) return;
        float x = relative ? 0f : normX(event.getX());
        float y = relative ? 0f : normY(event.getY());
        if (!relative) {
            sendMouseEvent(cs, MOUSE_ACT_ABS_MOVE, 0, x, y, 0f, 0f);
        }
        for (int b : ANDROID_MOUSE_BUTTONS) {
            if ((diff & b) != 0) {
                int act = ((cur & b) != 0) ? MOUSE_ACT_BTN_DOWN : MOUSE_ACT_BTN_UP;
                sendMouseEvent(cs, act, mapMouseButton(b), x, y, 0f, 0f);
            }
        }
        lastMouseButtons = cur;
    }

    boolean onCapturedPointer(MotionEvent event) {
        ControlServer cs = host.getControlServer();
        if (!host.isStreaming() || cs == null || host.getExclusiveMode() != 1) return false;
        if ((cs.getInputMask() & ControlServer.INPUT_MOUSE) == 0) return false;

        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_MOVE || action == MotionEvent.ACTION_HOVER_MOVE) {
            syncMouseButtons(cs, event, true);
            float dx = event.getX();
            float dy = event.getY();
            if (dx != 0f || dy != 0f) {
                sendMouseEvent(cs, MOUSE_ACT_REL_MOVE, 0, dx, dy, 0f, 0f);
            }
            return true;
        }
        if (action == MotionEvent.ACTION_SCROLL) {
            float sv = event.getAxisValue(MotionEvent.AXIS_VSCROLL);
            float sh = event.getAxisValue(MotionEvent.AXIS_HSCROLL);
            if (sv != 0f || sh != 0f) {
                sendMouseEvent(cs, MOUSE_ACT_SCROLL, 0, 0f, 0f, sv, sh);
            }
            return true;
        }
        if (action == MotionEvent.ACTION_BUTTON_PRESS || action == MotionEvent.ACTION_BUTTON_RELEASE) {
            int btn = mapMouseButton(event.getActionButton());
            lastMouseButtons = event.getButtonState();
            if (btn != 0) {
                int act = (action == MotionEvent.ACTION_BUTTON_PRESS) ? MOUSE_ACT_BTN_DOWN : MOUSE_ACT_BTN_UP;
                sendMouseEvent(cs, act, btn, 0f, 0f, 0f, 0f);
                return true;
            }
        }
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_UP) {
            syncMouseButtons(cs, event, true);
            return true;
        }
        return false;
    }

    boolean onTouch(MotionEvent event) {
        ControlServer cs = host.getControlServer();
        if (!host.isStreaming() || cs == null) return false;
        int mask = cs.getInputMask();
        if (mask == 0) return false;

        int actionMasked = event.getActionMasked();
        int actionIdx = event.getActionIndex();
        int toolType = event.getToolType(actionIdx);

        // Find any active stylus pointer even during multi-pointer ACTION_MOVE (palm + stylus).
        int stylusIdx = isStylusTool(toolType) ? actionIdx : -1;
        if (stylusIdx < 0) {
            for (int i = 0; i < event.getPointerCount(); i++) {
                if (isStylusTool(event.getToolType(i))) {
                    stylusIdx = i;
                    break;
                }
            }
        }

        if (stylusIdx >= 0) {
            if ((mask & ControlServer.INPUT_STYLUS) == 0) return false;
            int act;
            if (actionMasked == MotionEvent.ACTION_DOWN || (actionMasked == MotionEvent.ACTION_POINTER_DOWN && stylusIdx == actionIdx)) {
                act = 0;
            } else if (actionMasked == MotionEvent.ACTION_UP || (actionMasked == MotionEvent.ACTION_POINTER_UP && stylusIdx == actionIdx)
                    || actionMasked == MotionEvent.ACTION_CANCEL) {
                act = 2;
            } else {
                act = 1;
            }
            sendStylusEvent(cs, event, act, stylusIdx);
            return true;
        }

        if (isMouseEvent(event, toolType)) {
            if (!isJavaMouseKeyboardAllowed() || (mask & ControlServer.INPUT_MOUSE) == 0) return false;
            float nx = normX(event.getX());
            float ny = normY(event.getY());
            if (actionMasked == MotionEvent.ACTION_DOWN) {
                if (event.getButtonState() != lastMouseButtons) {
                    syncMouseButtons(cs, event, false);
                } else {
                    sendMouseEvent(cs, MOUSE_ACT_ABS_MOVE, 0, nx, ny, 0f, 0f);
                    sendMouseEvent(cs, MOUSE_ACT_BTN_DOWN, 1, nx, ny, 0f, 0f);
                }
            } else if (actionMasked == MotionEvent.ACTION_UP || actionMasked == MotionEvent.ACTION_CANCEL) {
                if (event.getButtonState() != lastMouseButtons) {
                    syncMouseButtons(cs, event, false);
                } else {
                    sendMouseEvent(cs, MOUSE_ACT_ABS_MOVE, 0, nx, ny, 0f, 0f);
                    sendMouseEvent(cs, MOUSE_ACT_BTN_UP, 1, nx, ny, 0f, 0f);
                }
            } else if (actionMasked == MotionEvent.ACTION_MOVE) {
                syncMouseButtons(cs, event, false);
                sendMouseEvent(cs, MOUSE_ACT_ABS_MOVE, 0, nx, ny, 0f, 0f);
            }
            return true;
        }

        if ((mask & ControlServer.INPUT_TOUCH) == 0) return false;
        int count = Math.min(event.getPointerCount(), 255);
        if (count <= 0) return false;
        ByteBuffer bb = ByteBuffer.allocate(2 + count * 17).order(ByteOrder.BIG_ENDIAN);
        bb.put(EVENT_TOUCH);
        bb.put((byte) (count & 0xFF));
        for (int i = 0; i < count; i++) {
            int pAct;
            if (actionMasked == MotionEvent.ACTION_DOWN || actionMasked == MotionEvent.ACTION_POINTER_DOWN) {
                pAct = (i == actionIdx) ? 0 : 1;
            } else if (actionMasked == MotionEvent.ACTION_UP || actionMasked == MotionEvent.ACTION_POINTER_UP) {
                pAct = (i == actionIdx) ? 2 : 1;
            } else if (actionMasked == MotionEvent.ACTION_CANCEL) {
                pAct = 3;
            } else {
                pAct = 1;
            }
            bb.putInt(event.getPointerId(i));
            bb.put((byte) pAct);
            bb.putFloat(normX(event.getX(i)));
            bb.putFloat(normY(event.getY(i)));
            bb.putFloat(clamp01(event.getPressure(i)));
        }
        if (actionMasked == MotionEvent.ACTION_MOVE) {
            cs.sendInputEvent(bb.array());
        } else {
            cs.sendReliableInputEvent(bb.array());
        }
        return true;
    }

    boolean onHover(MotionEvent event) {
        ControlServer cs = host.getControlServer();
        if (!host.isStreaming() || cs == null) return false;
        int mask = cs.getInputMask();
        if (mask == 0 || event.getPointerCount() == 0) return false;

        int action = event.getActionMasked();
        int toolType = event.getToolType(0);

        if (isStylusTool(toolType) && (mask & ControlServer.INPUT_STYLUS) != 0) {
            int act;
            if (action == MotionEvent.ACTION_HOVER_ENTER) act = 3;
            else if (action == MotionEvent.ACTION_HOVER_MOVE) act = 4;
            else if (action == MotionEvent.ACTION_HOVER_EXIT) act = 5;
            else return false;
            sendStylusEvent(cs, event, act, 0);
            return true;
        }

        if (isMouseEvent(event, toolType) && isJavaMouseKeyboardAllowed() && (mask & ControlServer.INPUT_MOUSE) != 0) {
            if (action == MotionEvent.ACTION_HOVER_ENTER || action == MotionEvent.ACTION_HOVER_MOVE) {
                sendMouseEvent(cs, MOUSE_ACT_ABS_MOVE, 0, normX(event.getX()), normY(event.getY()), 0f, 0f);
                return true;
            }
        }
        return false;
    }

    boolean onGenericMotion(MotionEvent event) {
        ControlServer cs = host.getControlServer();
        if (!host.isStreaming() || cs == null) return false;
        int mask = cs.getInputMask();
        if (!isJavaMouseKeyboardAllowed() || (mask & ControlServer.INPUT_MOUSE) == 0) return false;
        int toolType = event.getPointerCount() > 0 ? event.getToolType(0) : MotionEvent.TOOL_TYPE_UNKNOWN;
        if (!isMouseEvent(event, toolType)) return false;

        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_SCROLL) {
            float sv = event.getAxisValue(MotionEvent.AXIS_VSCROLL);
            float sh = event.getAxisValue(MotionEvent.AXIS_HSCROLL);
            sendMouseEvent(cs, MOUSE_ACT_SCROLL, 0, normX(event.getX()), normY(event.getY()), sv, sh);
            return true;
        }
        if (action == MotionEvent.ACTION_BUTTON_PRESS || action == MotionEvent.ACTION_BUTTON_RELEASE) {
            int btn = mapMouseButton(event.getActionButton());
            lastMouseButtons = event.getButtonState();
            if (btn != 0) {
                float nx = normX(event.getX());
                float ny = normY(event.getY());
                sendMouseEvent(cs, MOUSE_ACT_ABS_MOVE, 0, nx, ny, 0f, 0f);
                int act = (action == MotionEvent.ACTION_BUTTON_PRESS) ? MOUSE_ACT_BTN_DOWN : MOUSE_ACT_BTN_UP;
                sendMouseEvent(cs, act, btn, nx, ny, 0f, 0f);
                return true;
            }
        }
        if (action == MotionEvent.ACTION_MOVE || action == MotionEvent.ACTION_HOVER_MOVE) {
            if (event.isFromSource(InputDevice.SOURCE_MOUSE_RELATIVE)) {
                sendMouseEvent(cs, MOUSE_ACT_REL_MOVE, 0, event.getX(), event.getY(), 0f, 0f);
            } else {
                sendMouseEvent(cs, MOUSE_ACT_ABS_MOVE, 0, normX(event.getX()), normY(event.getY()), 0f, 0f);
            }
            return true;
        }
        return false;
    }

    private static int gamepadKeyBit(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_DPAD_UP: return 0x0001;
            case KeyEvent.KEYCODE_DPAD_DOWN: return 0x0002;
            case KeyEvent.KEYCODE_DPAD_LEFT: return 0x0004;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return 0x0008;
            case KeyEvent.KEYCODE_BUTTON_START: return 0x0010;
            case KeyEvent.KEYCODE_BUTTON_SELECT: return 0x0020;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return 0x0040;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return 0x0080;
            case KeyEvent.KEYCODE_BUTTON_L1: return 0x0100;
            case KeyEvent.KEYCODE_BUTTON_R1: return 0x0200;
            case KeyEvent.KEYCODE_BUTTON_MODE: return 0x0400;
            case KeyEvent.KEYCODE_BUTTON_A: return 0x1000;
            case KeyEvent.KEYCODE_BUTTON_B: return 0x2000;
            case KeyEvent.KEYCODE_BUTTON_X: return 0x4000;
            case KeyEvent.KEYCODE_BUTTON_Y: return 0x8000;
            default: return 0;
        }
    }

    private static short axisToI16(float v) {
        return (short) Math.round(clampRange(v, -1f, 1f) * 32767f);
    }

    private static int triggerToU8(float v) {
        return Math.round(clamp01(v) * 255f);
    }

    private void sendGamepadState(ControlServer cs) {
        ByteBuffer bb = ByteBuffer.allocate(15).order(ByteOrder.BIG_ENDIAN);
        bb.put(EVENT_GAMEPAD);
        bb.putInt(gamepadButtons);
        bb.putShort(gpLx);
        bb.putShort(gpLy);
        bb.putShort(gpRx);
        bb.putShort(gpRy);
        bb.put((byte) (gpLt & 0xFF));
        bb.put((byte) (gpRt & 0xFF));
        cs.sendInputEvent(bb.array());
    }

    boolean onDispatchGenericMotion(MotionEvent event) {
        ControlServer cs = host.getControlServer();
        if (!host.isStreaming() || cs == null) return false;
        if ((cs.getInputMask() & ControlServer.INPUT_GAMEPAD) == 0) return false;
        if (event.getActionMasked() != MotionEvent.ACTION_MOVE) return false;
        if (!event.isFromSource(InputDevice.SOURCE_JOYSTICK) && !event.isFromSource(InputDevice.SOURCE_GAMEPAD)) {
            return false;
        }

        gpLx = axisToI16(event.getAxisValue(MotionEvent.AXIS_X));
        gpLy = axisToI16(-event.getAxisValue(MotionEvent.AXIS_Y));
        float rx = event.getAxisValue(MotionEvent.AXIS_Z);
        if (rx == 0f) rx = event.getAxisValue(MotionEvent.AXIS_RX);
        float ry = event.getAxisValue(MotionEvent.AXIS_RZ);
        if (ry == 0f) ry = event.getAxisValue(MotionEvent.AXIS_RY);
        gpRx = axisToI16(rx);
        gpRy = axisToI16(-ry);
        float lt = Math.max(event.getAxisValue(MotionEvent.AXIS_LTRIGGER), event.getAxisValue(MotionEvent.AXIS_BRAKE));
        float rt = Math.max(event.getAxisValue(MotionEvent.AXIS_RTRIGGER), event.getAxisValue(MotionEvent.AXIS_GAS));
        gpLt = triggerToU8(lt);
        gpRt = triggerToU8(rt);

        float hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
        float hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
        gamepadButtons &= ~0x000F;
        if (hatY < -0.5f) gamepadButtons |= 0x0001;
        else if (hatY > 0.5f) gamepadButtons |= 0x0002;
        if (hatX < -0.5f) gamepadButtons |= 0x0004;
        else if (hatX > 0.5f) gamepadButtons |= 0x0008;
        sendGamepadState(cs);
        return true;
    }

    boolean onDispatchKey(KeyEvent event) {
        ControlServer cs = host.getControlServer();
        if (!host.isStreaming() || cs == null) return false;
        int action = event.getAction();
        if (action != KeyEvent.ACTION_DOWN && action != KeyEvent.ACTION_UP) return false;

        int mask = cs.getInputMask();
        int keyCode = event.getKeyCode();
        boolean fromGamepad = (event.getSource() & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                || (event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                || KeyEvent.isGamepadButton(keyCode);

        if (fromGamepad) {
            if ((mask & ControlServer.INPUT_GAMEPAD) != 0) {
                int bit = gamepadKeyBit(keyCode);
                if (bit != 0) {
                    if (action == KeyEvent.ACTION_DOWN) gamepadButtons |= bit;
                    else gamepadButtons &= ~bit;
                    sendGamepadState(cs);
                    return true;
                }
            }
            return false;
        }

        int excl = host.getExclusiveMode();
        if (keyCode == KeyEvent.KEYCODE_Q && action == KeyEvent.ACTION_DOWN
                && event.getRepeatCount() == 0
                && event.isCtrlPressed() && event.isAltPressed() && event.isShiftPressed()
                && (excl == 1 || (excl == 0 && host.isLayer1Capable()))) {
            host.onToggleLayer1Exclusive();
            return true;
        }

        if (isJavaMouseKeyboardAllowed() && (mask & ControlServer.INPUT_KEYBOARD) != 0) {
            if (keyCode != KeyEvent.KEYCODE_VOLUME_UP && keyCode != KeyEvent.KEYCODE_VOLUME_DOWN
                    && keyCode != KeyEvent.KEYCODE_VOLUME_MUTE && keyCode != KeyEvent.KEYCODE_POWER) {
                ByteBuffer bb = ByteBuffer.allocate(14).order(ByteOrder.BIG_ENDIAN);
                bb.put(EVENT_KEYBOARD);
                bb.put((byte) (action == KeyEvent.ACTION_DOWN ? 0 : 1));
                bb.putInt(keyCode);
                bb.putInt(event.getMetaState());
                bb.putInt(event.getUnicodeChar());
                cs.sendReliableInputEvent(bb.array());
                return true;
            }
        }
        return false;
    }
}
