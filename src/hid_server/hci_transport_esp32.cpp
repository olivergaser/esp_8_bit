#include <esp_bt.h>
#include <esp32-hal-log.h>
#include <esp32-hal-bt.h>
#include <nvs.h>
#include <ctype.h>
#include <string.h>

#if !defined(CONFIG_BT_ENABLED) || !defined(CONFIG_BLUEDROID_ENABLED)
#error Bluetooth is not enabled! Please run `make menuconfig` to enable it
#endif

#include "hci_transport.h"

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
    printf("hci_open: releasing BLE memory\n");
    esp_bt_controller_mem_release(ESP_BT_MODE_BLE);

    printf("hci_open: calling btStart\n");
    if (!btStart()) {
        printf("hci_open: btStart FAILED\n");
        return NULL;
    }
    printf("hci_open: btStart OK, registering VHCI callbacks\n");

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
