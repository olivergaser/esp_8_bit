# CLAUDE.md — esp_8_bit

Atari 8-bit / NES / SMS emulator on ESP32 with composite video output and Bluetooth Classic HID.
Fork of Peter Barrett's esp_8_bit. Active emulator: **Atari 800XL** (`EMU_ATARI`, NTSC).

## Build & Flash

```bash
# Compile
arduino-cli compile --fqbn esp32:esp32:esp32 .

# Flash (ESP32 on /dev/cu.usbserial-0001)
arduino-cli upload --fqbn esp32:esp32:esp32 --port /dev/cu.usbserial-0001 .

# Read serial (reset + capture 20 s)
python3 -c "
import serial, time, sys
s = serial.Serial('/dev/cu.usbserial-0001', 115200, timeout=0.5)
s.setDTR(False); s.setRTS(True); time.sleep(0.1); s.setRTS(False)
end = time.time() + 20
while time.time() < end:
    d = s.read(256)
    if d: sys.stdout.buffer.write(d); sys.stdout.flush()
s.close()
" | strings
```

> **Note:** Serial output becomes garbled once `video_init()` starts the I2S DMA ISR.
> All useful debug output must appear before that point.

## Git Workflow

- Remote `mine` → `https://github.com/olivergaser/esp_8_bit`
- Branch per attempt: `attempt/<description>`
- Only merge to `working/*` when picture + BT confirmed working
- Currently on: `attempt/bt-after-video-cart-malloc`

## Critical Startup Sequence

The ESP32 has ~320 KB DRAM split between emulator and BT. Order matters:

```
setup()
  mount_filesystem()          SPIFFS
  NewEmulator()               creates Emu object (no memory yet)
  xTaskCreatePinnedToCore     emu_task on core 0

core 0 — emu_task:
  gui_start()                 selects ROM, calls init_screen()
    MALLOC32 Screen_atari     92 160 bytes (MALLOC_CAP_32BIT)
    MALLOC32 MEMORY_mem       65 540 bytes
    MALLOC32 _lines, os, cart buffers
    Util_malloc(16384)        ROM loaded via fread (heap_caps_malloc 32-bit)
  _lines = video_buffer()     signals core 1

core 1 — loop():
  wait for _lines             emulator fully initialised
  video_init()                starts I2S DMA ISR → UART becomes unreadable
  hid_init("emu32")           btStart() → BT Classic
  _inited = true
  → hid_update() each frame
```

**Never call `hid_init` / `btStart` before `video_init`.**
`btStart()` hangs if NVS flash operations (e.g. `nvs_erase_all`) run in the same call path — flash-bus contention with the emulator task causes a deadlock. Always keep NVS writes out of the `hid_init` → `btStart` path.

**Never call `hid_update()` before `hid_init()`.**
`_hci` is null until `hci_init()` is called inside `HIDSource` constructor; calling `hci_update()` before that crashes with LoadProhibited.

## Memory Layout (MALLOC_CAP_32BIT pool, ~226 KB at boot)

| Allocation | Size |
|---|---|
| Screen_atari | 92 160 B |
| MEMORY_mem | 65 540 B |
| _lines | 960 B |
| under_atarixl_os | 16 384 B |
| under_cart809F | 8 192 B |
| under_cartA0BF | 8 192 B |
| ROM via Util_malloc | 16 384 B |
| Remaining for BT | ~18 KB |

BT controller uses the BLE-released region (~100 KB) via `esp_bt_controller_mem_release(ESP_BT_MODE_BLE)` before `btStart()`.

## Key Files

| File | Purpose |
|---|---|
| `esp_8_bit.ino` | Main sketch: startup sequence, loop, perf stats |
| `src/emu_atari800.cpp` | Atari emulator wrapper; `init_screen()`, audio fix |
| `src/atari800/util.c` | `Util_malloc` → `heap_caps_malloc(MALLOC_CAP_32BIT)` |
| `src/atari800/cartridge.c` | ROM load via `Util_malloc+fread` (not `map_file`) |
| `src/hid_server/hci_transport_esp32.cpp` | `hci_open()`: BLE release + btStart + VHCI callbacks |
| `src/hid_server/hci_server.cpp` | HCI state machine, inquiry, L2CAP, link keys |
| `src/hid_server/hid_server.cpp` | `HIDSource`, `hid_init`, `hid_update` |
| `src/media.h` | Embedded ROM data (zlib-compressed inline arrays) |
| `src/gui.cpp` | Game selector UI |

## Audio Fix (POKEY)

POKEY outputs unsigned 8-bit audio centered at 128 (not 0).
Correct conversion in `emu_atari800.cpp`:

```cpp
virtual int audio_buffer(int16_t* b, int len) {
    int n = frame_sample_count();
    Sound_Callback((uint8_t*)b, n);
    uint8_t* b8 = (uint8_t*)b;
    for (int i = n-1; i >= 0; i--)
        b[i] = (int16_t)((b8[i] - 128) << 8);
    return n;
}
```

## Cartridge Loading

Original code used `map_file()` which requires an `app1` OTA partition absent on this board.
Fixed in `cartridge.c`: both raw and CART-format ROMs now use `Util_malloc + fread`.
`free_cart()` calls `free(cart->base)` (raw) or `free(cart->image)` (CART, where `base == NULL`).

## BT / HID Stack

- Custom HCI stack over ESP32 VHCI (no bluedroid profiles)
- `HCI::ready_to_send()` fires when VHCI accepts commands → sends `HCI_RESET`
- Init chain: RESET → READ_BUFFER_SIZE → READ_BD_ADDR → WRITE_CLASS_OF_DEVICE → WRITE_SCAN_ENABLE (3 = inquiry+page) → MASK_INITED
- On INITED: `hci_start_inquiry(5)` — 5-second inquiry window
- On INQUIRY_DONE: connect to found HID devices, or re-inquire
- Link keys stored in NVS namespace `"esp_8_bit"` (key = hex BD address)
- `clear_bt_link_keys()` exists in `hci_transport_esp32.cpp` — do NOT call it in the `hid_init` path (NVS erase deadlocks with btStart)

### T50 Controller Pairing

1. Boot ESP32, wait for Atari picture (~8 s)
2. Immediately put T50 into pairing mode (hold pair button until LED blinks fast)
3. ESP32 runs 5-second inquiry right after `hid_init`
4. T50 must be in pairing mode during that window

## Arduino / ESP32 API Notes (esp32:esp32 2.0.17)

- `setCpuFrequencyMhz(240)` — replaces deprecated `rtc_clk_cpu_freq_set(RTC_CPU_FREQ_240M)`
- `getCpuFrequencyMhz()` — replaces `rtc_clk_cpu_freq_value(rtc_clk_cpu_freq_get())`
- `disableCore0WDT()` / `disableCore1WDT()` — needed; emulator tasks run long
