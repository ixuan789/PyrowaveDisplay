#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define MAX_DEVICES 32
#define MAX_TP_SLOTS 10
#define MASK_KEYBOARD 0x04
#define MASK_MOUSE 0x08
#define MASK_WATCH_HOTPLUG 0x80
#define BITS_PER_LONG (8 * sizeof(unsigned long))
#define NLONGS(x) (((x) + BITS_PER_LONG - 1) / BITS_PER_LONG)

static inline bool test_bit(const unsigned long *arr, int bit) {
    return ((arr[bit / BITS_PER_LONG] >> (bit % BITS_PER_LONG)) & 1UL) != 0;
}

typedef struct {
    int32_t id;
    int32_t x;
    int32_t y;
} TpSlot;

typedef struct {
    int fd;
    int event_num;
    bool is_kbd;
    bool is_mouse;
    bool is_trackpad;
    int dx;
    int dy;
    int wheel_v;
    int wheel_h;
    int32_t tp_min_x;
    int32_t tp_min_y;
    int32_t tp_max_x;
    int32_t tp_max_y;
    int32_t tp_res_x;
    int32_t tp_res_y;
    int tp_cur_slot;
    int tp_btn_left;
    bool tp_dirty;
    TpSlot tp_slots[MAX_TP_SLOTS];
} GrabDev;

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static bool write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR && !g_stop) continue;
            return false;
        }
        if (w == 0) return false;
        off += (size_t)w;
    }
    return true;
}

static bool emit_line(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return false;
    return write_all(STDOUT_FILENO, buf, (size_t)n);
}

static bool has_event_num(const GrabDev *devs, int count, int num) {
    for (int i = 0; i < count; i++) {
        if (devs[i].event_num == num) return true;
    }
    return false;
}

static int scan_and_grab(GrabDev *devs, int *count, int mask, bool do_grab, int *eacces_out) {
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        if ((errno == EACCES || errno == EPERM) && eacces_out) (*eacces_out)++;
        return 0;
    }
    int added = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && *count < MAX_DEVICES) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        char *endp = NULL;
        long num = strtol(ent->d_name + 5, &endp, 10);
        if (!endp || *endp != '\0' || num < 0 || num > 1024) continue;
        if (has_event_num(devs, *count, (int)num)) continue;

        char path[64];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            if ((errno == EACCES || errno == EPERM) && eacces_out) (*eacces_out)++;
            continue;
        }

        unsigned long ev_bits[NLONGS(EV_MAX + 1)];
        unsigned long key_bits[NLONGS(KEY_MAX + 1)];
        unsigned long rel_bits[NLONGS(REL_MAX + 1)];
        unsigned long abs_bits[NLONGS(ABS_MAX + 1)];
        unsigned long prop_bits[NLONGS(INPUT_PROP_MAX + 1)];
        memset(ev_bits, 0, sizeof(ev_bits));
        memset(key_bits, 0, sizeof(key_bits));
        memset(rel_bits, 0, sizeof(rel_bits));
        memset(abs_bits, 0, sizeof(abs_bits));
        memset(prop_bits, 0, sizeof(prop_bits));

        ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits);
        if (test_bit(ev_bits, EV_KEY)) {
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits);
        }
        if (test_bit(ev_bits, EV_REL)) {
            ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits);
        }
        if (test_bit(ev_bits, EV_ABS)) {
            ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits);
        }
        ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits);

        bool has_rel_mouse = test_bit(ev_bits, EV_REL) && test_bit(ev_bits, EV_KEY) &&
                             test_bit(rel_bits, REL_X) && test_bit(rel_bits, REL_Y) &&
                             test_bit(key_bits, BTN_LEFT);

        bool is_trackpad = (mask & MASK_MOUSE) &&
                           test_bit(prop_bits, INPUT_PROP_POINTER) &&
                           !test_bit(prop_bits, INPUT_PROP_DIRECT) &&
                           !test_bit(key_bits, BTN_TOOL_PEN) &&
                           test_bit(ev_bits, EV_ABS) &&
                           test_bit(abs_bits, ABS_MT_POSITION_X) &&
                           test_bit(abs_bits, ABS_MT_POSITION_Y);

        // NEVER grab touchscreens, stylus, or touch-only devices.
        if (test_bit(prop_bits, INPUT_PROP_DIRECT) ||
            test_bit(key_bits, BTN_TOOL_PEN) ||
            (test_bit(key_bits, BTN_TOUCH) && !has_rel_mouse && !is_trackpad)) {
            close(fd);
            continue;
        }

        bool is_kbd = (mask & MASK_KEYBOARD) &&
                      test_bit(ev_bits, EV_KEY) &&
                      test_bit(key_bits, KEY_Q) &&
                      test_bit(key_bits, KEY_ENTER) &&
                      test_bit(key_bits, KEY_LEFTCTRL);

        bool is_mouse = (mask & MASK_MOUSE) && has_rel_mouse;

        if (!is_kbd && !is_mouse && !is_trackpad) {
            close(fd);
            continue;
        }

        if (do_grab) {
            if (ioctl(fd, EVIOCGRAB, 1) < 0) {
                if ((errno == EACCES || errno == EPERM) && eacces_out) (*eacces_out)++;
                close(fd);
                continue;
            }
        }

        GrabDev *d = &devs[(*count)++];
        memset(d, 0, sizeof(*d));
        d->fd = fd;
        d->event_num = (int)num;
        d->is_kbd = is_kbd;
        d->is_mouse = is_mouse;
        d->is_trackpad = is_trackpad;
        for (int s = 0; s < MAX_TP_SLOTS; s++) d->tp_slots[s].id = -1;
        if (is_trackpad) {
            struct input_absinfo abs_x, abs_y, abs_slot;
            memset(&abs_x, 0, sizeof(abs_x));
            memset(&abs_y, 0, sizeof(abs_y));
            memset(&abs_slot, 0, sizeof(abs_slot));
            ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
            ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
            if (ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &abs_slot) == 0) {
                d->tp_cur_slot = abs_slot.value;
            }
            d->tp_min_x = abs_x.minimum;
            d->tp_min_y = abs_y.minimum;
            int32_t span_x = abs_x.maximum - abs_x.minimum;
            int32_t span_y = abs_y.maximum - abs_y.minimum;
            d->tp_max_x = span_x > 0 ? span_x : 3200;
            d->tp_max_y = span_y > 0 ? span_y : 2136;
            d->tp_res_x = abs_x.resolution > 0 ? abs_x.resolution : 40;
            d->tp_res_y = abs_y.resolution > 0 ? abs_y.resolution : 40;
        }
        added++;
    }
    closedir(dir);
    return added;
}

static void count_by_type(const GrabDev *devs, int count, int *kbd, int *mouse, int *trackpad) {
    int k = 0, m = 0, t = 0;
    for (int i = 0; i < count; i++) {
        if (devs[i].is_kbd) k++;
        if (devs[i].is_mouse) m++;
        if (devs[i].is_trackpad) t++;
    }
    *kbd = k;
    *mouse = m;
    *trackpad = t;
}

static void reset_pending_motion(GrabDev *devs, int count) {
    for (int i = 0; i < count; i++) {
        devs[i].dx = 0;
        devs[i].dy = 0;
        devs[i].wheel_v = 0;
        devs[i].wheel_h = 0;
        devs[i].tp_dirty = false;
    }
}

static void release_all(GrabDev *devs, int count) {
    for (int i = 0; i < count; i++) {
        if (devs[i].fd >= 0) {
            ioctl(devs[i].fd, EVIOCGRAB, 0);
            close(devs[i].fd);
            devs[i].fd = -1;
        }
    }
}

static int map_mouse_btn(uint16_t code) {
    switch (code) {
        case BTN_LEFT:   return 1;
        case BTN_RIGHT:  return 2;
        case BTN_MIDDLE: return 3;
        case BTN_SIDE:   return 4;
        case BTN_EXTRA:  return 5;
        default:         return 0;
    }
}

static bool emit_trackpad_frame(const GrabDev *d) {
    int active_count = 0;
    for (int s = 0; s < MAX_TP_SLOTS; s++) {
        if (d->tp_slots[s].id >= 0) active_count++;
    }
    char line[512];
    int len = snprintf(line, sizeof(line), "T %d %d %d %d %d %d",
                       d->tp_max_x, d->tp_max_y,
                       d->tp_res_x, d->tp_res_y,
                       d->tp_btn_left, active_count);
    for (int s = 0; s < MAX_TP_SLOTS && len > 0 && (size_t)len < sizeof(line) - 40; s++) {
        if (d->tp_slots[s].id >= 0) {
            int32_t x = d->tp_slots[s].x - d->tp_min_x;
            int32_t y = d->tp_slots[s].y - d->tp_min_y;
            if (x < 0) x = 0;
            if (y < 0) y = 0;
            len += snprintf(line + len, sizeof(line) - (size_t)len,
                            " %d %d %d", d->tp_slots[s].id, x, y);
        }
    }
    if (len <= 0 || (size_t)len >= sizeof(line) - 2) return true;
    line[len++] = '\n';
    return write_all(STDOUT_FILENO, line, (size_t)len);
}

int main(int argc, char **argv) {
    int raw_mask = (argc >= 2) ? (int)strtol(argv[1], NULL, 0) : 0;
    bool watch_hotplug = (raw_mask & MASK_WATCH_HOTPLUG) != 0;
    int mask = raw_mask & (MASK_KEYBOARD | MASK_MOUSE);
    if (mask == 0) {
        emit_line("FALLBACK reason=mask_disabled\n");
        return 0;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGPIPE, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    GrabDev devs[MAX_DEVICES];
    int dev_count = 0;
    int eacces_count = 0;

    scan_and_grab(devs, &dev_count, mask, true, &eacces_count);
    if (dev_count == 0 && (!watch_hotplug || eacces_count > 0)) {
        emit_line("FALLBACK reason=%s\n", eacces_count > 0 ? "permission_denied" : "no_devices");
        return 0;
    }

    int stdin_flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (stdin_flags >= 0) fcntl(STDIN_FILENO, F_SETFL, stdin_flags | O_NONBLOCK);
    int n_kbd = 0, n_mouse = 0, n_tp = 0;
    count_by_type(devs, dev_count, &n_kbd, &n_mouse, &n_tp);
    if (!emit_line("OK grabbed=%d kbd=%d mouse=%d trackpad=%d\n", dev_count, n_kbd, n_mouse, n_tp)) {
        release_all(devs, dev_count);
        return 0;
    }

    bool grabbed = true;
    bool lctrl = false, rctrl = false;
    bool lalt = false, ralt = false;
    bool lshift = false, rshift = false;
    int64_t last_scan_ms = now_ms();
    int64_t last_hb_ms = last_scan_ms;

    while (!g_stop && (dev_count > 0 || watch_hotplug)) {
        // pfds[0..dev_count-1] = evdev fds; pfds[dev_count] = STDIN; pfds[dev_count+1] = STDOUT
        struct pollfd pfds[MAX_DEVICES + 2];
        for (int i = 0; i < dev_count; i++) {
            pfds[i].fd = devs[i].fd;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }
        int stdin_idx = dev_count;
        int stdout_idx = dev_count + 1;
        pfds[stdin_idx].fd = STDIN_FILENO;
        pfds[stdin_idx].events = POLLIN | POLLHUP | POLLERR;
        pfds[stdin_idx].revents = 0;
        pfds[stdout_idx].fd = STDOUT_FILENO;
        pfds[stdout_idx].events = POLLERR | POLLHUP;
        pfds[stdout_idx].revents = 0;

        int rc = poll(pfds, (nfds_t)(dev_count + 2), 1000);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[stdout_idx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            break;
        }
        if (pfds[stdin_idx].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            break;
        }
        if (pfds[stdin_idx].revents & POLLIN) {
            char sink[64];
            ssize_t r = read(STDIN_FILENO, sink, sizeof(sink));
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                break;
            }
        }

        for (int i = 0; i < dev_count && !g_stop; ) {
            bool remove_dev = false;
            if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                remove_dev = true;
            } else if (pfds[i].revents & POLLIN) {
                struct input_event evs[64];
                ssize_t n = read(devs[i].fd, evs, sizeof(evs));
                if (n < 0) {
                    if (errno != EAGAIN && errno != EINTR) remove_dev = true;
                } else if (n == 0) {
                    remove_dev = true;
                } else {
                    size_t nevs = (size_t)n / sizeof(struct input_event);
                    for (size_t e = 0; e < nevs && !g_stop; e++) {
                        const struct input_event *ev = &evs[e];
                        if (ev->type == EV_KEY) {
                            if (ev->code == KEY_LEFTCTRL)   lctrl  = (ev->value != 0);
                            if (ev->code == KEY_RIGHTCTRL)  rctrl  = (ev->value != 0);
                            if (ev->code == KEY_LEFTALT)    lalt   = (ev->value != 0);
                            if (ev->code == KEY_RIGHTALT)   ralt   = (ev->value != 0);
                            if (ev->code == KEY_LEFTSHIFT)  lshift = (ev->value != 0);
                            if (ev->code == KEY_RIGHTSHIFT) rshift = (ev->value != 0);

                            bool ctrl = lctrl || rctrl;
                            bool alt = lalt || ralt;
                            bool shift = lshift || rshift;

                            if (ev->code == KEY_Q && ev->value == 1 && ctrl && alt && shift) {
                                grabbed = !grabbed;
                                for (int j = 0; j < dev_count; j++) {
                                    ioctl(devs[j].fd, EVIOCGRAB, grabbed ? 1 : 0);
                                }
                                reset_pending_motion(devs, dev_count);
                                bool ok = true;
                                if (!grabbed) {
                                    if (lctrl)  ok &= emit_line("K 0 %u\n", (unsigned)KEY_LEFTCTRL);
                                    if (rctrl)  ok &= emit_line("K 0 %u\n", (unsigned)KEY_RIGHTCTRL);
                                    if (lalt)   ok &= emit_line("K 0 %u\n", (unsigned)KEY_LEFTALT);
                                    if (ralt)   ok &= emit_line("K 0 %u\n", (unsigned)KEY_RIGHTALT);
                                    if (lshift) ok &= emit_line("K 0 %u\n", (unsigned)KEY_LEFTSHIFT);
                                    if (rshift) ok &= emit_line("K 0 %u\n", (unsigned)KEY_RIGHTSHIFT);
                                    ok &= emit_line("T 0 0 0 0 0 0\n");
                                    ok &= emit_line("G 0\n");
                                } else {
                                    ok &= emit_line("G 1\n");
                                }
                                if (!ok) { g_stop = 1; break; }
                                continue;
                            }

                            if (devs[i].is_trackpad && ev->code == BTN_LEFT) {
                                devs[i].tp_btn_left = (ev->value != 0) ? 1 : 0;
                                if (grabbed) devs[i].tp_dirty = true;
                                continue;
                            }

                            if (!grabbed) continue;

                            if (ev->code < BTN_MISC) {
                                if ((mask & MASK_KEYBOARD) && (ev->value == 0 || ev->value == 1)) {
                                    if (!emit_line("K %d %u\n", ev->value, (unsigned)ev->code)) {
                                        g_stop = 1;
                                        break;
                                    }
                                }
                            } else if ((mask & MASK_MOUSE) && devs[i].is_mouse) {
                                int btn = map_mouse_btn(ev->code);
                                if (btn != 0 && (ev->value == 0 || ev->value == 1)) {
                                    if (!emit_line("B %d %d\n", ev->value, btn)) {
                                        g_stop = 1;
                                        break;
                                    }
                                }
                            }
                        } else if (ev->type == EV_ABS && devs[i].is_trackpad) {
                            if (ev->code == ABS_MT_SLOT) {
                                devs[i].tp_cur_slot = ev->value;
                            } else {
                                int slot = devs[i].tp_cur_slot;
                                if (slot >= 0 && slot < MAX_TP_SLOTS) {
                                    switch (ev->code) {
                                        case ABS_MT_TRACKING_ID:
                                            devs[i].tp_slots[slot].id = ev->value;
                                            if (grabbed) devs[i].tp_dirty = true;
                                            break;
                                        case ABS_MT_POSITION_X:
                                            devs[i].tp_slots[slot].x = ev->value;
                                            if (grabbed) devs[i].tp_dirty = true;
                                            break;
                                        case ABS_MT_POSITION_Y:
                                            devs[i].tp_slots[slot].y = ev->value;
                                            if (grabbed) devs[i].tp_dirty = true;
                                            break;
                                        default:
                                            break;
                                    }
                                }
                            }
                        } else if (ev->type == EV_REL && grabbed && (mask & MASK_MOUSE)) {
                            switch (ev->code) {
                                case REL_X:      devs[i].dx += ev->value; break;
                                case REL_Y:      devs[i].dy += ev->value; break;
                                case REL_WHEEL:  devs[i].wheel_v += ev->value; break;
                                case REL_HWHEEL: devs[i].wheel_h += ev->value; break;
                                default: break;
                            }
                        } else if (ev->type == EV_SYN && ev->code == SYN_REPORT && grabbed && (mask & MASK_MOUSE)) {
                            if (devs[i].dx != 0 || devs[i].dy != 0 ||
                                devs[i].wheel_v != 0 || devs[i].wheel_h != 0) {
                                if (!emit_line("M %d %d %d %d\n",
                                               devs[i].dx, devs[i].dy,
                                               devs[i].wheel_v, devs[i].wheel_h)) {
                                    g_stop = 1;
                                    break;
                                }
                                devs[i].dx = 0;
                                devs[i].dy = 0;
                                devs[i].wheel_v = 0;
                                devs[i].wheel_h = 0;
                            }
                            if (devs[i].is_trackpad && devs[i].tp_dirty) {
                                if (!emit_trackpad_frame(&devs[i])) {
                                    g_stop = 1;
                                    break;
                                }
                                devs[i].tp_dirty = false;
                            }
                        }
                    }
                }
            }

            if (remove_dev) {
                ioctl(devs[i].fd, EVIOCGRAB, 0);
                close(devs[i].fd);
                devs[i] = devs[dev_count - 1];
                pfds[i] = pfds[dev_count - 1];
                dev_count--;
                count_by_type(devs, dev_count, &n_kbd, &n_mouse, &n_tp);
                if (!emit_line("D kbd=%d mouse=%d trackpad=%d\n", n_kbd, n_mouse, n_tp)) {
                    g_stop = 1;
                    break;
                }
            } else {
                i++;
            }
        }

        int64_t now = now_ms();
        if (now - last_hb_ms >= 1000) {
            // Heartbeat forces broken-pipe detection even when no input events occur.
            if (!write_all(STDOUT_FILENO, "H\n", 2)) {
                break;
            }
            last_hb_ms = now;
        }
        if (grabbed && (now - last_scan_ms >= 2000)) {
            if (scan_and_grab(devs, &dev_count, mask, true, NULL) > 0) {
                count_by_type(devs, dev_count, &n_kbd, &n_mouse, &n_tp);
                if (!emit_line("D kbd=%d mouse=%d trackpad=%d\n", n_kbd, n_mouse, n_tp)) {
                    break;
                }
            }
            last_scan_ms = now;
        }
    }

    release_all(devs, dev_count);
    return 0;
}
