/* Copyright (c) 2020, Peter Barrett
**
** Permission to use, copy, modify, and/or distribute this software for
** any purpose with or without fee is hereby granted, provided that the
** above copyright notice and this permission notice appear in all copies.
**
** THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
** WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
** WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR
** BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES
** OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS,
** WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION,
** ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS
** SOFTWARE.
*/

#include "esp_system.h"
#include "esp_int_wdt.h"
#include "esp_spiffs.h"
#include "esp_bt.h"
#include "src/hid_server/hci_server.h"

#define PERF  // some stats about where we spend our time
#include "src/emu.h"
#include "src/video_out.h"

// esp_8_bit
// Atari 8 computers, NES and SMS game consoles on your TV with nothing more than a ESP32 and a sense of nostalgia
// Supports NTSC/PAL composite video, Bluetooth Classic keyboards and joysticks

//  Choose one of the video standards: PAL,NTSC
#define VIDEO_STANDARD NTSC

//  Choose one of the following emulators: EMU_NES,EMU_SMS,EMU_ATARI
#define EMULATOR EMU_ATARI

//  Many emus work fine on a single core (S2), file system access can cause a little flickering
//  #define SINGLE_CORE

// The filesystem should contain folders named for each of the emulators i.e.
//    atari800
//    nofrendo
//    smsplus
// Folders will be auto-populated on first launch with a built in selection of sample media.
// Use 'ESP32 Sketch Data Upload' from the 'Tools' menu to copy a prepared data folder to ESP32

// Create a new emulator, messy ifdefs ensure that only one links at a time
Emu* NewEmulator()
{
  #if (EMULATOR==EMU_NES)
  return NewNofrendo(VIDEO_STANDARD);
  #endif
  #if (EMULATOR==EMU_SMS)
  return NewSMSPlus(VIDEO_STANDARD);
  #endif
  #if (EMULATOR==EMU_ATARI)
  return NewAtari800(VIDEO_STANDARD);
  #endif
  printf("Must choose one of the following emulators: EMU_NES,EMU_SMS,EMU_ATARI\n");
}

Emu* _emu = 0;            // emulator running on core 0
uint32_t _frame_time = 0;
uint32_t _drawn = 1;
bool _inited = false;
TaskHandle_t _emu_task_handle = NULL;

// Static stack for emu_task — lives in .bss (not heap), so it doesn't consume
// runtime free8 heap. Gives libatari800_init() ~7.8 KB of stack room, enough
// for all code paths including -cart cartridge loading (which needs >6 KB).
static StaticTask_t _emu_task_tcb;
static StackType_t  _emu_task_stack[8192];


void emu_init()
{
    std::string folder = "/" + _emu->name;
    gui_start(_emu,folder.c_str());
    _drawn = _frame_counter;
}

void emu_loop()
{
    // wait for blanking before drawing to avoid tearing
    video_sync();

    // Draw a frame, update sound, process hid events
    uint32_t t = xthal_get_ccount();
    gui_update();
    _frame_time = xthal_get_ccount() - t;
    _lines = _emu->video_buffer();
    _drawn++;
}

// dual core mode runs emulator on comms core
void emu_task(void* arg)
{
    disableCore0WDT();
    printf("emu_task %s running on core %d at %dmhz\n",
      _emu->name.c_str(),xPortGetCoreID(),(int)getCpuFrequencyMhz());
    emu_init();
    for (;;)
      emu_loop();
}

esp_err_t mount_filesystem()
{
  printf("\n\n\nesp_8_bit\n\nmounting spiffs (will take ~15 seconds if formatting for the first time)....\n");
  uint32_t t = millis();
  esp_vfs_spiffs_conf_t conf = {
    .base_path = "",
    .partition_label = NULL,
    .max_files = 5,
    .format_if_mount_failed = true  // force?
  };
  esp_err_t e = esp_vfs_spiffs_register(&conf);
  if (e != 0)
    printf("Failed to mount or format filesystem: %d. Use 'ESP32 Sketch Data Upload' from 'Tools' menu\n",e);
  vTaskDelay(1);
  printf("... mounted in %d ms\n",millis()-t);
  return e;
}

void setup()
{
  setCpuFrequencyMhz(240);
  disableCore0WDT();
  disableCore1WDT();

  // clear_bt_link_keys();  // disabled

  mount_filesystem();                       // mount the filesystem!
  _emu = NewEmulator();                     // create the emulator!

  #ifdef SINGLE_CORE
  emu_init();
  hid_init("emu32");
  video_init(_emu->cc_width,_emu->flavor,_emu->composite_palette(),_emu->standard); // start the A/V pump on app core
  #else
  #if (EMULATOR == EMU_NES)
  xTaskCreatePinnedToCore(emu_task, "emu_task", 5*1024, NULL, 0, &_emu_task_handle, 0);
  #else
  // Use static stack (8 KB in .bss) so libatari800_init() has ~7.8 KB of room
  // without consuming runtime heap — keeps post-BT free8 above 2048 threshold.
  _emu_task_handle = xTaskCreateStaticPinnedToCore(
      emu_task, "emu_task", sizeof(_emu_task_stack), NULL, 0,
      _emu_task_stack, &_emu_task_tcb, 0);
  #endif
  #endif
}

#ifdef PERF
void perf()
{
  static int _next = 0;
  if (_drawn >= _next) {
    float elapsed_us = 120*1000000/(_emu->standard ? 60 : 50);
    _next = _drawn + 120;

    printf("frame_time:%d drawn:%d displayed:%d blit_ticks:%d->%d, isr time:%2.2f%%\n",
      _frame_time/240,_drawn,_frame_counter,_blit_ticks_min,_blit_ticks_max,(_isr_us*100)/elapsed_us);

    _blit_ticks_min = 0xFFFFFFFF;
    _blit_ticks_max = 0;
    _isr_us = 0;
  }
}
#else
void perf(){};
#endif

// this loop always runs on app_core (1).
void loop()
{
  #ifdef SINGLE_CORE
  emu_loop();
  #else
  if (!_inited) {
    if (_lines) {
      printf("video_init\n");
      video_init(_emu->cc_width,_emu->flavor,_emu->composite_palette(),_emu->standard); // start the A/V pump
      printf("hid_init\n");
      hid_init("emu32");                    // BT after video — picture is priority
      _inited = true;
    } else {
      vTaskDelay(1);
    }
  }
  #endif

  // HID input processing on Core 1 (8 KB stack) — safe for the full call chain.
  // gui_update() on Core 0 does audio+video only (no hid_get calls there anymore).
  if (_inited)
    gui_hid_poll();

  // ROM insert deferred from Core 0 (3 KB stack) to Core 1 (8 KB loopTask stack).
  // vTaskSuspend on a *different* task (emu_task on Core 0) is safe from Core 1.
  if (_inited)
    gui_exec_insert(_emu_task_handle);

  // Debug: print loopTask stack high-water mark once per 120 frames
  static int _hwm_next = 0;
  if (_drawn >= _hwm_next) {
    _hwm_next = _drawn + 120;
    printf("loopTask HWM: %u bytes free\n", uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));
  }

  // update the bluetooth edr/hid stack
  if (_inited)
    hid_update();

  // Dump some stats
  perf();
}
