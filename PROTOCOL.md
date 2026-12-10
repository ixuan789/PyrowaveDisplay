# PWD1 视频协议

Windows 作为发送端，连接本机 `127.0.0.1:47100`。`adb -d forward tcp:47100 tcp:47100` 把连接转到 Android 上同一回环地址。一个 TCP 连接对应一个画面尺寸和一种色度格式。首版只用 SDR、8 位、BT.709 全范围，色度中心为 `128/255`，4:2:0 使用中心采样。外层整数均为无符号大端序。

## 连接头

| 偏移 | 字节数 | 含义 |
|---|---:|---|
| 0 | 4 | ASCII `PWD1`，即 `50 57 44 31` |
| 4 | 2 | 宽，单位为像素 |
| 6 | 2 | 高，单位为像素 |
| 8 | 1 | `0` 表示 4:2:0，`1` 表示 4:4:4 |
| 9 | 1 | 色彩模式：`0` 表示 SDR 8 位全范围 BT.709（默认），`1` 表示 HDR10 10 位 PQ (ST.2084) 全范围 BT.2020 |
| 10 | 2 | 全零 |

宽、高各为 16 到 4096 像素，总量上限为 8,294,400 像素；4:2:0 的宽、高都必须为偶数。1920×1080 4:4:4 的完整连接头为 `50 57 44 31 07 80 04 38 01 00 00 00`。更改尺寸或色度时关闭连接，重新发送连接头。

## 视频帧与回执

每帧先发 `u32 frame_bytes`，随后连续发 `frame_bytes` 字节的帧体。帧体由一个或多个 `u32 packet_bytes` 和紧随其后的原样 PyroWave 包组成。`frame_bytes` **包含**每个 4 字节包长，**不含**自己的 4 个字节。帧体最大 16 MiB。每个包至少 8 字节、长度为 4 的倍数。一次 TCP 写操作与包边界相互独立，两端都需处理短读和短写。

复用 v1 PyroWave 编码器 `186f0393b77f7755953b5ecde994bb1cec2e4155` 的码流。每帧取 `pyrowave_encoder_packetize()` 实际返回的 `out_packets` 个 `offset/size` 切片，按原顺序封装。第一个包保留编解码器自带的起始记录，统一使用这一帧的序号。内层负载逐字节复制。内置样片使用 4096 字节包边界。首版外层省去了 RTP、FEC 和额外压缩层。[上游编码器](https://github.com/Themaister/pyrowave/tree/186f0393b77f7755953b5ecde994bb1cec2e4155)

Android 完成该帧解码并把缓冲提交给 Surface 后，回写一个字节 `01`。发送端一次只保留一个待确认帧，等 `01` 再发下一帧。回执可用于约束队列和定位联调问题；屏幕实际扫描显示的时刻需要另测。静止画面可以不发数据。自然结束时在完整帧边界关闭连接，Android 自动回到等待页面。非法头、非法长度、解码失败或收不完整的帧会关闭本次连接。会话头或已开始接收的帧，连续 15 秒没有收到后续数据就超时。

Windows 编码端使用与自己链接的 PyroWave 库配套的头文件。样片编码端的 C API 是 0.6，APK 内的解码库使用 1.0。两端交换 v1 码流。跨版本直接复用头文件会遇到部分像素格式枚举值差异。[解码库的 v1 兼容样本与维护说明](https://github.com/alantian/moonlight-pyrowave/tree/a309a7d07678de8f27675f5135a9f247e56b334d#update-policy)

## 校对发送器

[测试片段](app/src/main/assets/color-bars.pwd) 是带完整连接头的八帧 PWD1 数据，512×288、4:4:4。文件 SHA-256 为 `b49705bf3b12730d7559a17a9da53eb994389164b27c09fd95edb308b79bee70`。可以顺序读取前 12 字节，再逐帧读取 `4 + frame_bytes` 字节，收到回执再继续。循环播放时只重复帧记录，连接头只发一次。[可运行的发送示例](tools/demo.ps1)

---

# PWC1 控制、输入回传与遥测协议（端口 47102）

Windows 连接本机 `127.0.0.1:47102`（经 `adb -s <serial> forward tcp:47102 tcp:47102` 转发至 Android `ControlServer`）。所有整数字段均为无符号大端序（有符号坐标/摇杆标注为 `i16`/`f32`，`f32` 为 IEEE-754 大端序）。

## 连接头与帧格式

连接建立后，发送端先发送 4 字节魔数 `PWC1`（`50 57 43 31`）。随后双向消息均使用统一分帧：

| 偏移 | 字节数 | 含义 |
|---|---:|---|
| 0 | 1 | `msg_type` |
| 1 | 4 | `payload_len`（u32 BE，最大 16 MiB） |
| 5 | `payload_len` | `payload` |

## PC → Android 消息

- `0x01` `SET_ORIENTATION`（1 字节）：
  - `0` = 自动（传感器）
  - `1` = 横屏 0° (`LANDSCAPE`)
  - `2` = 竖屏 90° (`PORTRAIT`)
  - `3` = 反向横屏 180° (`REVERSE_LANDSCAPE`)
  - `4` = 反向竖屏 270° (`REVERSE_PORTRAIT`)
- `0x02` `SET_INPUT_MASK`（1 字节位掩码）：
  - `bit 0 (0x01)` = 多点触控
  - `bit 1 (0x02)` = 手写笔
  - `bit 2 (0x04)` = 键盘
  - `bit 3 (0x08)` = 鼠标 / 触控板
  - `bit 4 (0x10)` = 游戏手柄
- `0x03` `DECODE_BENCH_REQ`（14 + `frame_bytes` 字节）：
  - `u16 width`, `u16 height`, `u16 target_fps`, `u8 chroma` (`0`=4:2:0, `1`=4:4:4), `u8 hdr` (`0`=SDR, `1`=HDR10), `u16 duration_ms`, `u32 frame_bytes`, 紧随 `frame_bytes` 字节的单个 PWD1 帧体（即 `u32 packet_bytes + packet` 序列）。
  - Android 在本地循环解码该帧 `duration_ms` 毫秒（不受 USB 带宽限制），结束后回复 `0x83`。
- `0x04` `SET_EXCLUSIVE_MODE`（1 字节）：
  - `0` = 退出键鼠独占（释放 `requestPointerCapture`，恢复本地键鼠并弹出提示）
  - `1` = App 层键鼠独占（启用 `SurfaceView.requestPointerCapture()` + `dispatchKeyEvent` 拦截，`Ctrl+Alt+Shift+Q` 退出/重入）
  - `2` = 内核级 `evdev` 键鼠独占（由 `pw-input-grab` 接管键鼠，App 端抑制重复键鼠转发，仅保留触控/手写笔并弹出提示）
- `0x05` `SET_COLOR_CONFIG`（4 字节）：
  - `u8 gamut`：`0` = 标准 (`sRGB` / `BT.709`)，`1` = 广色域 (`Display P3` / `BT.2020`)
  - `u8 gamma`：`0` = 标准 (`sRGB` / `PQ`)，`1` = `Gamma 2.2`（暗部校正）
  - `u16 hdr_max_nits`（BE）：设备实测峰值亮度（如 `800`，`0` 表示默认 `800`），用于 `VK_EXT_hdr_metadata` 上报

## Android → PC 消息

- `0x81` `TELEMETRY`（12 字节，串流期间约每 500ms 发送一次）：
  - `u32 dec_avg_us`, `u32 dec_last_us`, `u16 dec_fps_x10`, `u16 dec_load_pct_x10`
- `0x82` `INPUT_EVENT`（首字节为 `sub_type`）：
  - `0x01` 触控：`[u8 0x01][u8 count]` + `count` × `[u32 pointer_id][u8 action(0=down,1=move,2=up,3=cancel)][f32 norm_x][f32 norm_y][f32 pressure]`
  - `0x02` 手写笔：`[u8 0x02][u8 action(0=down,1=move,2=up,3=hover_enter,4=hover_move,5=hover_exit)][u8 buttons(bit0=barrel,bit1=eraser)][f32 norm_x][f32 norm_y][f32 pressure][f32 tilt_x][f32 tilt_y]`
  - `0x03` 键盘：`[u8 0x03][u8 action(0=down,1=up)][u32 android_keycode][u32 meta_state][u32 unicode_char]`
  - `0x04` 鼠标/触控板：`[u8 0x04][u8 action(0=move_rel,1=move_abs,2=btn_down,3=btn_up,4=scroll)][u8 button(1=L,2=R,3=M,4=X1,5=X2)][f32 x_or_dx][f32 y_or_dy][f32 scroll_v][f32 scroll_h]`
  - `0x05` 游戏手柄：`[u8 0x05][u32 buttons_mask][i16 lx][i16 ly][i16 rx][i16 ry][u8 lt][u8 rt]`
- `0x83` `DECODE_BENCH_RESULT`（15 字节）：
  - `u8 ok` (`1`=成功, `0`=失败), `u16 frames_decoded`, `u32 elapsed_ms`, `u32 avg_decode_us`, `u32 p95_decode_us`
- `0x84` `RECONNECT_REQUEST`（0 字节）：
  - Android 端用户点击「重新连接」时发送，通知 PC 立即重置并重建视频/音频会话。
