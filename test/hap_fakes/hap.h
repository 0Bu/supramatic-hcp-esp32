#pragma once
#include "esp_err.h"
using hap_status_t        = int;
using hap_event_t         = int;
constexpr int HAP_SUCCESS = 0, HAP_FAIL = -1, HAP_TRANSPORT_WIFI = 1,
              HAP_CID_GARAGE_DOOR_OPENER = 4;
constexpr int HAP_STATUS_SUCCESS = 0, HAP_STATUS_COMM_ERR = -70402,
              HAP_STATUS_WR_ON_RDONLY = -70404, HAP_STATUS_VAL_INVALID = -70410;
constexpr int HAP_EVENT_CTRL_CONNECTED = 1, HAP_EVENT_CTRL_DISCONNECTED = 2;
union hap_val_t {
    int  i;
    bool b;
};
struct hap_char_t {
    hap_val_t value{};
    int       status{};
    unsigned  owner_ctrl{};
    bool      notification{};
};
struct hap_write_data_t {
    hap_status_t* status;
    hap_char_t*   hc{};
    hap_val_t     val{};
};
struct hap_read_data_t {
    hap_char_t*   hc;
    hap_status_t* status;
};
struct hap_acc_t;
struct hap_acc_cfg_t {
    char *name{}, *manufacturer{}, *model{}, *serial_num{}, *fw_rev{}, *pv{};
    int   cid{};
    int (*identify_routine)(hap_acc_t*){};
};
struct hap_serv_t {
    hap_char_t chars[3]{};
    int (*read_cb)(hap_char_t*, hap_status_t*, void*, void*){};
    int (*write)(hap_write_data_t*, int, void*, void*){};
};
struct hap_acc_t {
    hap_acc_cfg_t cfg{};
};
void        hap_project_set_read_status(hap_char_t*, hap_status_t);
void        hap_project_notify(hap_char_t*);
int         hap_char_update_val(hap_char_t*, hap_val_t*);
const char* hap_req_get_ctrl_id(void*);
unsigned    hap_get_paired_controller_count();
int         hap_init(int);
void        hap_set_setup_code(const char*);
int         hap_set_setup_id(const char*);
hap_acc_t*  hap_acc_create(hap_acc_cfg_t*);
hap_char_t* hap_serv_get_char_by_uuid(hap_serv_t*, const char*);
void        hap_serv_set_read_cb(hap_serv_t*, int (*)(hap_char_t*, hap_status_t*, void*, void*));
void        hap_serv_set_write_cb(hap_serv_t*, int (*)(hap_write_data_t*, int, void*, void*));
int         hap_acc_add_serv(hap_acc_t*, hap_serv_t*);
void        hap_add_accessory(hap_acc_t*);
void        hap_register_event_handler(void (*)(hap_event_t, void*));
int         hap_start();
int         hap_stop();
void        hap_acc_delete(hap_acc_t*);
void        hap_serv_delete(hap_serv_t*);
