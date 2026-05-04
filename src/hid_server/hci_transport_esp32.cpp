#include <esp_bt.h>
#include <esp32-hal-log.h>
#include <esp32-hal-bt.h>
#include <nvs.h>
#include <ctype.h>
#include <string.h>
#include <esp_heap_caps.h>

#if !defined(CONFIG_BT_ENABLED) || !defined(CONFIG_BLUEDROID_ENABLED)
#error Bluetooth is not enabled! Please run `make menuconfig` to enable it
#endif

#include "hci_transport.h"

extern void sys_msg(const char* m);

//=============================================================================================
//=============================================================================================
//  hci transport for esp32

// wrapper for vhci
struct {
    hci_on_packet_handler handler;
    void* handler_ref;
    hci_on_ready_to_send_handler ready_handler;
    void* ready_handler_ref;
    esp_vhci_host_callback_t _cb;
} _hci_transport;


hci_handle hci_open()
{
    sys_msg("BT: hci_open enter");
    char buf[64];
    printf("hci_open: releasing BLE memory\n");
    esp_bt_controller_mem_release(ESP_BT_MODE_BLE);

    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE) {
        size_t free8  = heap_caps_get_free_size(MALLOC_CAP_8BIT);
        size_t big8   = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        size_t freedma = heap_caps_get_free_size(MALLOC_CAP_DMA);
        size_t bigdma  = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
        printf("Pre-BT heap: free8=%u big8=%u freeDMA=%u bigDMA=%u\n",
            (unsigned)free8, (unsigned)big8, (unsigned)freedma, (unsigned)bigdma);

        esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
        cfg.mode = ESP_BT_MODE_CLASSIC_BT;   // matches mem_release(BLE) above
        cfg.bt_max_acl_conn = 4;  // allow retries without hitting "Connection Limit Exceeded"
        cfg.bt_max_sync_conn = 0;
        esp_err_t err = esp_bt_controller_init(&cfg);
        if (err != ESP_OK) {
            // Pack DRAM stats INTO the failure message so the user can read them.
            snprintf(buf, sizeof(buf), "FAIL %d D8:%dk dma:%dk", (int)err,
                (int)(free8/1024), (int)(freedma/1024));
            sys_msg(buf);
            return NULL;
        }
        sys_msg("BT: ctrl_init OK");
    }

    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) {
        sys_msg("BT: ctrl_enable...");
        esp_err_t err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
        if (err != ESP_OK) {
            snprintf(buf, sizeof(buf), "BT: enable FAIL %d", (int)err);
            sys_msg(buf);
            return NULL;
        }
    }

    // bounded wait for ENABLED state
    int waits = 0;
    while (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED && waits < 50) {
        vTaskDelay(20 / portTICK_PERIOD_MS);
        waits++;
    }
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_ENABLED) {
        sys_msg("BT: never reached ENABLED");
        return NULL;
    }
    sys_msg("BT: ENABLED");
    printf("hci_open: BT controller enabled, registering VHCI\n");

    _hci_transport._cb.notify_host_recv = [](uint8_t *data, uint16_t len) -> int {
        if (_hci_transport.handler)
            _hci_transport.handler(&_hci_transport,data,len,_hci_transport.handler_ref);
        return 0;
    };
    _hci_transport._cb.notify_host_send_available = []() {
        printf("hci: ready_to_send fired\n");
        if (_hci_transport.ready_handler)
            _hci_transport.ready_handler(&_hci_transport,_hci_transport.ready_handler_ref);
    };

    esp_vhci_host_register_callback(&_hci_transport._cb);
    sys_msg("BT: VHCI registered");
    printf("hci_open: done, BT stack running\n");
    return &_hci_transport;
}

int hci_close(hci_handle h)
{
    btStop();
    return 0;
}

void hci_set_packet_handler(hci_handle h, hci_on_packet_handler p, void* ref)
{
    _hci_transport.handler = p;
    _hci_transport.handler_ref = ref;
}

void hci_set_ready_to_send_handler(hci_handle h, hci_on_ready_to_send_handler p, void* ref)
{
    _hci_transport.ready_handler = p;
    _hci_transport.ready_handler_ref = ref;
}

int  hci_send(hci_handle h, const uint8_t* data, int len)
{
    esp_vhci_host_send_packet((uint8_t*)data,(uint16_t)len);
    return 0;
}

int  hci_send_available(hci_handle h)
{
    return esp_vhci_host_check_send_available();
}

// store and load link keys
uint32_t _nvs_handle = 0;
static uint32_t open_nvs()
{
    nvs_open("esp_8_bit", NVS_READWRITE, &_nvs_handle);
    if (!_nvs_handle)
        printf("_nvs_handle open failed!\n");
#if 0
    nvs_iterator_t it = nvs_entry_find("nvs", "esp_8_bit", NVS_TYPE_ANY);
    while (it != NULL) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        it = nvs_entry_next(it);
        printf("key '%s', type '%d' \n", info.key, info.type);
    };
#endif
    return _nvs_handle;
}

// Erase ALL stored BT link keys (once) so fresh pairing works after firmware update.
// Uses a "cleared" marker key so this only runs once per firmware flash.
void clear_bt_link_keys()
{
    nvs_handle_t h = 0;
    if (nvs_open("esp_8_bit", NVS_READWRITE, &h) != ESP_OK || !h)
        return;

    // Check if we already cleared on this firmware version
    char marker[4] = {0};
    size_t sz = sizeof(marker);
    if (nvs_get_str(h, "btclr", marker, &sz) == ESP_OK && marker[0] == '3') {
        nvs_close(h);
        return;  // already cleared, don't repeat
    }

    // First boot after flash: erase all entries (link keys + prefs — game auto-loads anyway)
    printf("BT: clearing all stored link keys for fresh pairing\n");
    nvs_erase_all(h);
    nvs_set_str(h, "btclr", "3");
    nvs_commit(h);
    nvs_close(h);
}

int sys_get_pref(const char* key, char* value, int max_len)
{
    value[0] = 0;
    uint32_t h = open_nvs();
    if (!h)
        return 0;
    size_t s = max_len;
    if (ESP_OK == nvs_get_str(h, key, value, &s)) {
       // printf("sys_get_pref %s:%s %d\n",key,value,(int)s);
        return (int)s;
    }
    return 0;
}

void sys_set_pref(const char* key, const char* value)
{
    uint32_t h = open_nvs();
    if (!h)
        return;
    //printf("sys_set_pref %s:%s\n",key,value);
    if (ESP_OK == nvs_set_str(h, key, value))
        nvs_commit(h);
    else
        printf("sys_set_pref %s:%s failed (key length <= 15?)\n",key,value);
}
