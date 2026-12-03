# SPDX-License-Identifier: AGPL-3.0-only
"""Narrow changes to the pinned SDK; preserve every upstream license header."""
def replace(path, before, after, count=1):
    text = path.read_text()
    if text.count(before) != count:
        raise ValueError(f'overlay anchor mismatch: {path.name}')
    path.write_text(text.replace(before, after))

def replace_function(path, signature, body):
    text = path.read_text()
    start = text.index(signature)
    brace = text.index('{', start)
    end, depth = brace + 1, 1
    while depth:
        if text[end] == '{': depth += 1
        elif text[end] == '}': depth -= 1
        end += 1
    path.write_text(text[:brace] + '{\n' + body + '\n}' + text[end:])

def apply(root, pin):
    homekit = root / 'components/homekit'
    core = homekit / 'esp_hap_core'
    platform = homekit / 'esp_hap_platform'
    replace(core / 'CMakeLists.txt', '        src/esp_hap_wifi.c\n', '')
    replace(platform / 'CMakeLists.txt', 'src/hap_platform_keystore.c ', '')
    # The application owns the shared responder. HAP adds/removes only its own service.
    mdns = core / 'src/esp_hap_mdns.c'
    replace(mdns, 'static bool mdns_init_done;\n', '')
    replace_function(mdns, 'int hap_mdns_init()', '    return HAP_SUCCESS; /* Project responder owner. */')
    replace_function(mdns, 'int hap_mdns_deinit()', '    return HAP_SUCCESS; /* Never free the shared responder. */')
    # Keep network/HAP work off the dedicated Core-1 HCP responder.
    replace(platform / 'src/hap_platform_httpd.c',
            '    config.task_priority  = tskIDLE_PRIORITY+5;',
            '    config.core_id = 0;\n    config.task_priority  = tskIDLE_PRIORITY+5;')
    replace_function(core / 'src/esp_hap_main.c', 'int hap_loop_start()',
        '    if (!loop_started) {\n'
        '        if (xTaskCreatePinnedToCore(hap_loop_task, "hap-loop", hap_priv.cfg.task_stack_size, NULL,\n'
        '                hap_priv.cfg.task_priority, NULL, 0) != pdPASS) return HAP_FAIL;\n'
        '        loop_started = true;\n    }\n    return HAP_SUCCESS;')
    # The product explicitly keeps pairing available while unpaired, without a gesture.
    replace_function(core / 'src/esp_hap_pair_setup.c', 'void hap_start_pairing_mode_timer(void)',
                     '    /* Untimed project pairing policy. Per-session SRP deadlines remain. */')
    for name in ('hap_reset_to_factory', 'hap_reset_homekit_data', 'hap_reset_pairings',
                 'hap_reboot_accessory', 'hap_reset_network', 'hap_trigger_network_switch',
                 'hap_trigger_network_revert'):
        replace_function(core / 'src/esp_hap_main.c', f'int {name}(',
                         '    return HAP_FAIL; /* Only the project owns reset and network management. */')
    controllers = core / 'src/esp_hap_controllers.c'
    replace(controllers, '#include <esp_hap_pair_setup.h>',
            '#include <esp_hap_pair_setup.h>\n#include <esp_hap_pair_verify.h>')
    replace(controllers, '\tctrl_data->valid = true;\n', '')
    replace(controllers, '    hap_report_event(HAP_EVENT_CTRL_PAIRED,',
            '    ctrl_data->valid = true; /* Publish only after checked persistence. */\n'
            '    hap_report_event(HAP_EVENT_CTRL_PAIRED,')
    replace(controllers, 'void hap_controller_remove(hap_ctrl_data_t *ctrl_data)',
            'int hap_controller_remove(hap_ctrl_data_t *ctrl_data)')
    replace(controllers, '\tif (!ctrl_data)\n        return;',
            '\tif (!ctrl_data)\n        return HAP_SUCCESS;')
    replace(controllers, '    hap_keystore_delete(HAP_KEYSTORE_NAMESPACE_CTRL, index_str);',
            '    if (hap_keystore_delete(HAP_KEYSTORE_NAMESPACE_CTRL, index_str) != HAP_SUCCESS)\n'
            '        return HAP_FAIL;\n    hap_close_sessions_of_ctrl(ctrl_data);')
    replace(controllers, '    hap_report_event(HAP_EVENT_CTRL_UNPAIRED, id, sizeof(id));',
            '    hap_report_event(HAP_EVENT_CTRL_UNPAIRED, id, sizeof(id));\n    return HAP_SUCCESS;')
    replace(core / 'src/priv_includes/esp_hap_controllers.h',
            'void hap_controller_remove(hap_ctrl_data_t *ctrl_data);',
            'int hap_controller_remove(hap_ctrl_data_t *ctrl_data);')
    pairings = core / 'src/esp_hap_pairings.c'
    replace_function(pairings, 'void hap_remove_all_controllers()',
        '    for (int i = 0; i < HAP_MAX_CONTROLLERS; ++i) {\n'
        '        if (hap_priv.controllers[i].valid &&\n'
        '            hap_controller_remove(&hap_priv.controllers[i]) != HAP_SUCCESS) return HAP_FAIL;\n'
        '    }\n    return HAP_SUCCESS;')
    replace(pairings, 'void hap_remove_all_controllers()', 'int hap_remove_all_controllers()')
    failure = ('{\n        hap_prepare_error_tlv(STATE_M2, kTLVError_Unknown, buf, bufsize, outlen);\n'
               '        return HAP_FAIL;\n    }')
    replace(pairings, '\thap_close_sessions_of_ctrl(ctrl);\n\thap_controller_remove(ctrl);',
            '    if (hap_controller_remove(ctrl) != HAP_SUCCESS) ' + failure)
    replace(pairings, '\t\thap_remove_all_controllers();',
            '        if (hap_remove_all_controllers() != HAP_SUCCESS) ' + failure)
    # Rotating the UI code invalidates an already-running SRP exchange as well.
    setup = core / 'src/esp_hap_pair_setup.c'
    replace(setup, '#define PS_CTX_INIT\t1',
            'static uint32_t project_code_generation;\n#define PS_CTX_INIT\t1')
    replace(core / 'src/priv_includes/esp_hap_pair_setup.h', '    uint32_t pairing_flags;',
            '    uint32_t pairing_flags;\n    uint32_t project_code_generation;')
    replace(setup, '    ps_ctx->sock_fd = sock_fd;',
            '    ps_ctx->sock_fd = sock_fd;\n    ps_ctx->project_code_generation = project_code_generation;')
    replace(setup, '\tuint8_t recv_state = hap_pair_setup_get_received_state(buf, inlen);',
            '    if (ps_ctx && ps_ctx->process == PROCESS_PAIR_SETUP &&\n'
            '        ps_ctx->project_code_generation != project_code_generation) {\n'
            '        hap_pair_setup_ctx_clean(ps_ctx);\n        *ctx = NULL;\n'
            '        hap_prepare_error_tlv(STATE_M2, kTLVError_Authentication, buf, bufsize, outlen);\n'
            '        return HAP_FAIL;\n    }\n'
            '\tuint8_t recv_state = hap_pair_setup_get_received_state(buf, inlen);')
    replace(setup, '    hap_priv.setup_code = strdup(setup_code);',
            '    hap_priv.setup_code = strdup(setup_code);\n    ++project_code_generation;')
    # Pairing endpoints must not acknowledge failed persistence, including updates of an admin.
    replace(core / 'src/esp_hap_pair_setup.c', '    hap_controller_save(ps_ctx->ctrl);',
            '    if (hap_controller_save(ps_ctx->ctrl) != HAP_SUCCESS) {\n'
            '        hap_prepare_error_tlv(STATE_M6, kTLVError_Unknown, buf, bufsize, outlen);\n'
            '        return HAP_FAIL;\n    }')
    replace(pairings, '\t\t\tctrl->info.perms = perms;',
            '            uint8_t previous_perms = ctrl->info.perms;\n\t\t\tctrl->info.perms = perms;')
    replace(pairings, '\t\t\thap_controller_save(ctrl);',
            '            if (hap_controller_save(ctrl) != HAP_SUCCESS) {\n'
            '                ctrl->info.perms = previous_perms;\n'
            '                hap_prepare_error_tlv(STATE_M2, kTLVError_Unknown, buf, bufsize, outlen);\n'
            '                return HAP_FAIL;\n            }')
    replace(pairings, '\t\thap_controller_save(ctrl);',
            '        if (hap_controller_save(ctrl) != HAP_SUCCESS) {\n'
            '            hap_prepare_error_tlv(STATE_M2, kTLVError_Unknown, buf, bufsize, outlen);\n'
            '            return HAP_FAIL;\n        }')
    # Never revive a partially stored identity or silently ignore malformed controllers.
    database = core / 'src/esp_hap_database.c'
    replace(database, '        val_size = sizeof(hap_priv.ltska);',
            '        if (val_size != sizeof(id)) return HAP_FAIL;\n'
            '        val_size = sizeof(hap_priv.ltska);')
    for field, key in (('ltska', 'LTSKA'), ('ltpka', 'LTPKA')):
        replace(database,
            f'        hap_keystore_get(HAP_KEYSTORE_NAMESPACE_HAPMAIN, HAP_KEY_{key}, hap_priv.{field}, &val_size);',
            f'        if (hap_keystore_get(HAP_KEYSTORE_NAMESPACE_HAPMAIN, HAP_KEY_{key}, hap_priv.{field}, &val_size) != HAP_SUCCESS ||\n'
            f'            val_size != sizeof(hap_priv.{field})) return HAP_FAIL;')
    replace(controllers, '                acc_paired = true;\n            }',
            '                acc_paired = true;\n            } else return HAP_FAIL;')
    replace(database, '\thap_controllers_init();',
            '\tif (hap_controllers_init() != HAP_SUCCESS) return HAP_FAIL;')
    # A current-value error must mask database, reads, write responses and notifications.
    replace(core / 'src/priv_includes/esp_hap_char.h', '    hap_val_t       val;',
            '    hap_val_t       val;\n    hap_status_t project_read_status;')
    with (core / 'include/hap.h').open('a') as stream:
        stream.write('\n/* Project status seam for unavailable HCP observations. */\n'
                     '#ifdef __cplusplus\nextern "C" {\n#endif\n'
                     'void hap_project_set_read_status(hap_char_t *hc, hap_status_t status);\n'
                     'void hap_project_notify(hap_char_t *hc);\n'
                     '#ifdef __cplusplus\n}\n#endif\n')
    with (core / 'src/esp_hap_char.c').open('a') as stream:
        stream.write('\nvoid hap_project_set_read_status(hap_char_t *hc, hap_status_t status)\n'
                     '{\n    __hap_char_t *c = (__hap_char_t *)hc;\n'
                     '    if (c->project_read_status != status) {\n'
                     '        c->project_read_status = status;\n        hap_queue_event(hc);\n    }\n}\n'
                     '\nvoid hap_project_notify(hap_char_t *hc)\n{\n    hap_queue_event(hc);\n}\n')
    ip = core / 'src/esp_hap_ip_services.c'
    for char, json in [('hc', 'jptr'), ('hc', 'jstr'), ('hc', '&jstr'), ('_hc', '&jstr')]:
        before = f'hap_add_char_val_json({char}->format, "value", &{char}->val, {json});'
        after = f'if ({char}->project_read_status != HAP_STATUS_SUCCESS)\n'
        after += f'                json_gen_obj_set_null({json}, "value");\n'
        after += '            else\n                ' + before
        replace(ip, before, after)
    # Freeze the native registry graph to the product dependency inventory.
    idf_version = pin.get('idf', '')
    if not idf_version or any(ch not in '0123456789.' for ch in idf_version):
        raise ValueError('invalid IDF pin version')
    (core / 'idf_component.yml').write_text(
        f'dependencies:\n  idf: "=={idf_version}"\n' + ''.join(
            f'  espressif/{name}:\n    version: "=={pin[name]}"\n'
            for name in ('json_generator', 'json_parser', 'libsodium', 'mdns')))
    # Archive sources must report the SDK pin rather than an enclosing checkout's git HEAD.
    cmake = core / 'CMakeLists.txt'
    text = cmake.read_text()
    start = text.index('execute_process (')
    end = text.index('set(MFI_VER', start)
    text = text[:start] + f'set(GIT_COMMIT "{pin["commit"]}")\n' + text[end:]
    cmake.write_text(text)
