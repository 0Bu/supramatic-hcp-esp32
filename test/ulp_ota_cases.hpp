// Included inside the production OTA fixture's main(), only for the ULP family.
auto live_ulp = [&](unsigned epoch, unsigned progress) {
    observation.responder_ready = true;
    observation.garage.bus_seen = observation.garage.state_valid = true;
    observation.garage.actuator_error_valid                      = true;
    observation.garage.state                                     = DoorState::Closed;
    observation.counters.scan_polls                              = 1;
    observation.counters.status_polls = observation.transport.replies = progress;
    observation.transport.ulp                                         = {true, true, 7, 1, 322};
    observation.transport.ulp.control_epoch                           = epoch;
    observation.transport.ulp.max_status_gap_ticks                    = 21030;
    refresh_ulp();
};
auto source_proof = [&] {
    live_ulp(1, 1000);
    auto& f  = hcp_ulp_flash_receipt;
    f        = {};
    f.magic  = 0x55465031;
    f.state  = ulp::flash::Passed;
    f.nonce  = 12;
    f.cookie = 7;
    std::memcpy(f.elf, description.app_elf_sha256, 32);
    f.written = f.verified = f.erased = 0x400000;
    f.restored                        = 1;
    f.pass                            = 8;
    f.scans                           = 1;
    f.gap                             = 21030;
    f.check                           = ulp::flash::checksum(f);
    flash_probe::used                 = true;
    ota::previous_restart             = {0x55525031, 9, 7, {}, 0};
    std::memcpy(ota::previous_restart.elf, description.app_elf_sha256, 32);
    ota::previous_restart.check = ulp::restart_check(ota::previous_restart);
    headers.erase("X-OTA-Bench");
    headers["X-OTA-Mode"]  = "development";
    headers["X-OTA-Guard"] = "ulp-continuation";
    headers["X-ULP-Nonce"] = "12345678";
};
for (unsigned scenario = 0; scenario < 10; ++scenario) {
    reset();
    source_proof();
    if (scenario == 0) hcp_ulp_flash_receipt = {};
    if (scenario == 1) ota::previous_restart = {};
    if (scenario == 2) ++hcp_ulp_flash_receipt.check;
    if (scenario == 3) ++observation.transport.ulp.cookie;
    if (scenario == 4) ++observation.counters.crc_errors;
    if (scenario == 5) headers.erase("X-OTA-Guard");
    if (scenario == 6) headers["X-ULP-Nonce"] = "00000000";
    if (scenario == 7) body[384] ^= 1;
    if (scenario == 8) body[376] = 0; // Old locked ULP family is not a trial candidate.
    if (scenario == 9) observation.garage.state = DoorState::Closing;
    assert(upload() == ESP_FAIL && begins == 0 && writes == 0 && selections == 0 &&
           pause_requests == 0);
}
for (unsigned scenario = 0; scenario < 4; ++scenario) {
    reset();
    source_proof();
    if (scenario == 0) lose_pause_during = true;
    if (scenario == 1) end_fail = true;
    if (scenario == 2) lose_pause_end = true;
    if (scenario == 3) write_fail = true;
    assert(upload() == ESP_FAIL && selections == 0 && restarts == 0 && pause_requests == 0);
    assert(hcp_ulp_update_receipt.state == ulp::continuation::Failed);
    const auto old_begins = begins;
    position              = 0;
    assert(upload() == ESP_FAIL && begins == old_begins); // A failed transaction cannot replay.
}
for (const bool abort_fails : {false, true}) {
    reset();
    source_proof();
    disconnected_during_upload = true;
    ota_abort_fails            = abort_fails;
    assert(upload() == ESP_FAIL && aborts == 1 && writes > 0 && selections == 0);
    assert(hcp_ulp_update_receipt.state ==
           (abort_fails ? ulp::continuation::Failed : ulp::continuation::Retryable));
    disconnected_during_upload = false;
    position                   = 0;
    assert(upload() == ESP_FAIL && begins == 1); // Consumed nonce cannot be replayed.
    position               = 0;
    headers["X-ULP-Nonce"] = "12345679";
    if (abort_fails)
        assert(upload() == ESP_FAIL && begins == 1);
    else
        assert(upload() == ESP_OK && http_status == 202 && begins == 2 && selections == 0);
}
reset();
source_proof();
assert(upload() == ESP_OK && http_status == 202 && selections == 0 && pause_requests == 0);
char status[2048]{};
int  count = ota::build_status_json(status, sizeof(status));
assert(count > 0 && static_cast<size_t>(count) < sizeof(status));
assert(std::strstr(status, "\"version\":") &&
       std::strstr(status, "\"board\":\"atoms3_lite_a131\"") &&
       std::strstr(status, "\"elf_sha256\":") && std::strstr(status, "\"kind\":\"retained_ulp\"") &&
       std::strstr(status, "\"required\":false") && !hcp_pause_valid());
++observation.transport.ulp.rx_timing_errors;
clock_ms += 1600;
refresh_ulp();
ota::poll();
assert(restarts == 0 && boot_restores == 0 && selections == 0 &&
       hcp_ulp_update_receipt.state == ulp::continuation::Failed);

auto commit_boot = [&] {
    clock_ms += 1600;
    refresh_ulp();
    try {
        ota::poll();
        assert(false);
    } catch (const Restart&) {}
    assert(restarts == 1 && selections == 1);
};
reset();
source_proof();
status_stalled   = true;
receive_delay_ms = 200;
assert(upload() == ESP_FAIL && begins == 1 && writes > 0 && selections == 0 && restarts == 0);
assert(hcp_ulp_update_receipt.state == ulp::continuation::Failed);

auto candidate_boot = [&](uint32_t crc_count = 0, const char* version = "0.2.21-dev") {
    reset(true);
    running    = &part1;
    boot_state = ESP_OTA_IMG_PENDING_VERIFY;
    std::strcpy(description.version, version);
    std::memset(description.app_elf_sha256, 0x22, 32);
    live_ulp(2, 2000);
    observation.counters.crc_errors = crc_count;
    ota::initialize();
};

// Stable migration uses the same authenticated development transport and retained ULP ticket.
reset();
source_proof();
stable_candidate();
authorization = false;
assert(upload() == ESP_FAIL && http_status == 403 && begins == 0);
reset();
source_proof();
stable_candidate();
observation.garage.state = DoorState::Closing;
assert(upload() == ESP_FAIL && begins == 0 && selections == 0 && restarts == 0);
reset();
source_proof();
stable_candidate();
end_fail = true;
assert(upload() == ESP_FAIL && begins == 1 && selections == 0 && restarts == 0);
assert(hcp_ulp_update_receipt.state == ulp::continuation::Failed);
reset();
source_proof();
stable_candidate();
assert(upload() == ESP_OK && http_status == 202 && selections == 0 && barrier_held);
commit_boot();
candidate_boot(0, "0.2.21");
assert(ota::pending.load() && ota::approved_boot && !ota::legacy_bench_boot && barrier_held);
count = ota::build_status_json(status, sizeof(status));
assert(count > 0 && static_cast<size_t>(count) < sizeof(status));
assert(std::strstr(status, "\"channel\":\"stable\""));
for (uint64_t t = 1000; t <= 32000; t += 250) healthy_tick(t);
assert(confirmations == 1 && !ota::pending.load() && !barrier_held);

#ifdef SUPRAMATIC_STABLE_OTA
// The HTTPS adapter cannot bypass LAN's continuation and reboot guards.
assert(std::memcmp(ota::running_ulp_contract(), supramatic_ota_identity.ulp_contract, 128) == 0);
const std::string stable_session(32, 'a');
auto              stable_transfer = [&](StableSource& transport, const ota::StableImage& image,
                           uint32_t nonce = 0x12345678) {
    return ota::install_stable(transport.input(), image, nonce, stable_session.c_str(), authorized);
};
auto prepare_stable = [&] {
    reset();
    source_proof();
    stable_candidate();
};
prepare_stable();
StableSource successful_source;
successful_source.first_result = ota::StableInput::timeout;
expected_stable_close          = &successful_source.closes;
assert(stable_transfer(successful_source, signed_offer()));
expected_stable_close = nullptr;
assert(successful_source.closes == 1 && successful_source.reads > 1);
assert(successful_source.inhibited_on_close);
assert(begins == 1 && writes > 0 && ends == 1 && selections == 0 && barrier_held);
assert(written == body && ota::busy());
commit_boot();
candidate_boot(0, "0.2.21");
assert(ota::pending.load() && ota::approved_boot && barrier_held);
for (uint64_t t = 1000; t <= 32000; t += 250) healthy_tick(t);
assert(confirmations == 1 && !ota::pending.load() && !barrier_held);

prepare_stable();
StableSource unauthorized_source;
authorization = false;
assert(!stable_transfer(unauthorized_source, signed_offer()));
assert(unauthorized_source.closes == 1 && unauthorized_source.reads == 0 && begins == 0);

prepare_stable();
StableSource invalid_nonce_source;
assert(!stable_transfer(invalid_nonce_source, signed_offer(), 0));
assert(invalid_nonce_source.closes == 1 && invalid_nonce_source.reads == 0 && begins == 0);

prepare_stable();
StableSource moving_source;
observation.garage.state = DoorState::Closing;
assert(!stable_transfer(moving_source, signed_offer()));
assert(moving_source.closes == 1 && begins == 0 && selections == 0 && !barrier_held);

prepare_stable();
StableSource busy_source;
assert(ota::try_management());
assert(!stable_transfer(busy_source, signed_offer()));
assert(busy_source.closes == 1 && busy_source.reads == 0 && begins == 0);
ota::end_management();

// Stable HTTPS streams account for mbedTLS dynamic RX buffer overhead using
// stream_heap_reserve_bytes and stream_largest_block_reserve_bytes.
auto has_log = [&](const std::string& needle) {
    diagnostics::LogWindow window{};
    if (!diagnostics::ram_log.window(window)) return false;
    for (uint64_t seq = std::max(window.first, log_baseline + 1); seq <= window.last; ++seq) {
        diagnostics::LogEntry entry{};
        if (diagnostics::ram_log.read(seq, entry) &&
            std::string_view(entry.text).find(needle) != std::string_view::npos)
            return true;
    }
    return false;
};

prepare_stable();
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                     ota::stream_largest_block_reserve_bytes, 8000});
fake_free_internal    = ota::stream_heap_reserve_bytes;
fake_largest_internal = ota::stream_largest_block_reserve_bytes;
StableSource stream_floor_ok;
stream_floor_ok.on_close = [&] {
    fake_free_internal = std::max<size_t>(fake_free_internal, ota::validation_heap_reserve_bytes);
    fake_largest_internal =
        std::max<size_t>(fake_largest_internal, ota::validation_largest_block_bytes);
};
assert(stable_transfer(stream_floor_ok, signed_offer()));
assert(stream_floor_ok.closes == 1 && begins == 1 && ends == 1);

prepare_stable();
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes - 1,
                     ota::stream_largest_block_reserve_bytes, 8000});
fake_free_internal    = ota::stream_heap_reserve_bytes - 1;
fake_largest_internal = ota::stream_largest_block_reserve_bytes;
StableSource stream_health_low;
const auto   health_offer = signed_offer();
const auto   health_res =
    ota::transfer(stream_health_low.input(), health_offer.size, ota::UploadMode::Development,
                  0x12345678, stable_session.c_str(), authorized, &health_offer);
assert(health_res.status == 503 && std::strcmp(health_res.message, "update_health") == 0);
assert(stream_health_low.closes == 1 && begins == 0 && !barrier_held);
assert(has_log("OTA_UPLOAD_HEALTH stage=admission issues=0x0020"));

prepare_stable();
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                     ota::stream_largest_block_reserve_bytes - 1, 8000});
fake_free_internal    = ota::stream_heap_reserve_bytes;
fake_largest_internal = ota::stream_largest_block_reserve_bytes - 1;
StableSource stream_largest_health_low;
const auto largest_health_res = ota::transfer(stream_largest_health_low.input(), health_offer.size,
                                              ota::UploadMode::Development, 0x12345678,
                                              stable_session.c_str(), authorized, &health_offer);
assert(largest_health_res.status == 503 &&
       std::strcmp(largest_health_res.message, "update_health") == 0);
assert(stream_largest_health_low.closes == 1 && begins == 0 && !barrier_held);
assert(has_log("OTA_UPLOAD_HEALTH stage=admission issues=0x0040"));

prepare_stable();
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                     ota::stream_largest_block_reserve_bytes, 8000});
fake_free_internal    = ota::stream_heap_reserve_bytes;
fake_largest_internal = ota::stream_largest_block_reserve_bytes;
StableSource post_prefix_low_source;
post_prefix_low_source.on_first_read = [&] {
    ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                         ota::stream_largest_block_reserve_bytes - 1, 8000});
    fake_largest_internal = ota::stream_largest_block_reserve_bytes - 1;
};
const auto post_prefix_res =
    ota::transfer(post_prefix_low_source.input(), health_offer.size, ota::UploadMode::Development,
                  0x12345678, stable_session.c_str(), authorized, &health_offer);
assert(post_prefix_res.status == 503 && std::strcmp(post_prefix_res.message, "update_health") == 0);
assert(post_prefix_low_source.closes == 1 && begins == 0 && !barrier_held);
assert(has_log("OTA_UPLOAD_HEALTH stage=post_prefix issues=0x0040"));

prepare_stable();
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                     ota::stream_largest_block_reserve_bytes, 8000});
fake_free_internal    = ota::stream_heap_reserve_bytes - 1;
fake_largest_internal = ota::stream_largest_block_reserve_bytes;
StableSource stream_live_low;
assert(!stable_transfer(stream_live_low, signed_offer()));
assert(stream_live_low.closes == 1 && begins == 0 &&
       std::strcmp(ota::message, "Insufficient internal heap for firmware upload") == 0);

prepare_stable();
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                     ota::stream_largest_block_reserve_bytes, 8000});
fake_free_internal    = ota::stream_heap_reserve_bytes;
fake_largest_internal = ota::stream_largest_block_reserve_bytes - 1;
StableSource stream_live_largest_low;
assert(!stable_transfer(stream_live_largest_low, signed_offer()));
assert(stream_live_largest_low.closes == 1 && begins == 0 &&
       std::strcmp(ota::message, "Insufficient internal heap for firmware upload") == 0);

// A stale low-heap snapshot recovers within the bounded refresh loop once live heap and owner
// refresh catch up.
prepare_stable();
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes - 1,
                     ota::stream_largest_block_reserve_bytes - 1, 8000});
fake_free_internal    = ota::stream_heap_reserve_bytes;
fake_largest_internal = ota::stream_largest_block_reserve_bytes;
unsigned refresh_ticks{};
on_delay = [&] {
    if (++refresh_ticks == 2)
        ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                             ota::stream_largest_block_reserve_bytes, 8000});
};
StableSource stale_recovered_source;
stale_recovered_source.on_close = [&] {
    fake_free_internal = std::max<size_t>(fake_free_internal, ota::validation_heap_reserve_bytes);
    fake_largest_internal =
        std::max<size_t>(fake_largest_internal, ota::validation_largest_block_bytes);
};
assert(stable_transfer(stale_recovered_source, signed_offer()));
assert(stale_recovered_source.closes == 1 && begins == 1 && ends == 1);

// LAN POST /ota continues to enforce largest_block_reserve_bytes strictly.
reset();
source_proof();
ota::publish_health({clock_ms, true, true, false, false, ota::heap_reserve_bytes,
                     ota::largest_block_reserve_bytes - 1, 8000});
assert(upload() == ESP_FAIL && http_status == 503 && begins == 0 &&
       response.find("update_health") != std::string::npos);

prepare_stable();
StableSource eof_source;
eof_source.first_result = 0;
assert(!stable_transfer(eof_source, signed_offer()));
assert(eof_source.closes == 1 && eof_source.reads == 1 && begins == 0 && !barrier_held);

prepare_stable();
StableSource failed_source;
failed_source.stream_result = -1;
assert(!stable_transfer(failed_source, signed_offer()));
assert(failed_source.closes == 1 && failed_source.reads == 2 && begins == 0 && !barrier_held);

prepare_stable();
StableSource mismatched_version;
auto         version_offer = signed_offer();
std::strcpy(version_offer.version, "0.2.22");
assert(!stable_transfer(mismatched_version, version_offer));
assert(mismatched_version.closes == 1 && begins == 0 && !barrier_held);

prepare_stable();
StableSource mismatched_elf;
auto         elf_offer = signed_offer();
elf_offer.elf[0] ^= 1;
assert(!stable_transfer(mismatched_elf, elf_offer));
assert(mismatched_elf.closes == 1 && begins == 0 && !barrier_held);

prepare_stable();
StableSource mismatched_body;
auto         body_offer = signed_offer();
body.back() ^= 1;
assert(!stable_transfer(mismatched_body, body_offer));
assert(mismatched_body.closes == 1 && mismatched_body.inhibited_on_close);
assert(begins == 1 && writes > 0 && aborts == 1);
assert(ends == 0 && selections == 0 && !barrier_held);

prepare_stable();
StableSource bad_signature;
end_fail              = true;
expected_stable_close = &bad_signature.closes;
assert(!stable_transfer(bad_signature, signed_offer()));
expected_stable_close = nullptr;
assert(bad_signature.closes == 1 && ends == 1 && selections == 0 && !barrier_held);

prepare_stable();
StableSource recovered_stable;
fake_dip_at_query          = 5;
fake_recovered_free        = ota::validation_heap_reserve_bytes;
fake_recovered_largest     = ota::validation_largest_block_bytes;
fake_heap_recover_at_query = 7;
assert(stable_transfer(recovered_stable, signed_offer()));
assert(recovered_stable.closes == 1 && ends == 1 && !ota::transfer_active());
assert(heap_query_count >= 9);
// Low internal heap at reboot_at aborts boot selection before touching otadata.
fake_free_internal         = 24000;
fake_largest_internal      = 12000;
fake_dip_at_query          = 0;
fake_heap_recover_at_query = 0;
clock_ms += 1600;
refresh_ulp();
ota::poll();
assert(selections == 0 && restarts == 0 && !ota::transfer_active() &&
       ota::phase.load() == ota::Phase::Rejected &&
       hcp_ulp_update_receipt.state == ulp::continuation::Failed);

// stream_probe_health() enforces stream floors and refreshes stale heap snapshots boundedly.
reset();
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                     ota::stream_largest_block_reserve_bytes, 8000});
assert(ota::stream_probe_health());
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                     ota::stream_largest_block_reserve_bytes - 1, 8000});
fake_free_internal    = ota::stream_heap_reserve_bytes;
fake_largest_internal = ota::stream_largest_block_reserve_bytes;
unsigned probe_ticks{};
on_delay = [&] {
    if (++probe_ticks == 2)
        ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                             ota::stream_largest_block_reserve_bytes, 8000});
};
assert(ota::stream_probe_health() && probe_ticks == 2);
on_delay              = {};
fake_largest_internal = ota::stream_largest_block_reserve_bytes - 1;
ota::publish_health({clock_ms, true, true, false, false, ota::stream_heap_reserve_bytes,
                     ota::stream_largest_block_reserve_bytes - 1, 8000});
assert(!ota::stream_probe_health());
assert(has_log("OTA_UPLOAD_HEALTH stage=probe_stream issues=0x0040"));

// LAN-only previous-slot rollback admits a signed stable image matching the confirmed inactive
// slot's version and ELF SHA, and rejects missing header, invalid slot states, or ELF mismatches.
auto setup_previous_slot = [&](esp_ota_img_states_t prev_state, esp_err_t prev_err,
                               const char* prev_ver, uint8_t prev_elf_byte) {
    reset();
    running    = &part1;
    boot_state = ESP_OTA_IMG_VALID;
    std::strcpy(description.version, "0.7.79");
    std::memset(description.app_elf_sha256, 0x44, 32);
    ota::initialize();
    source_proof();
    inactive_state_override = true;
    inactive_state          = prev_state;
    inactive_state_err      = prev_err;
    custom_inactive_desc    = true;
    inactive_desc           = {};
    std::strcpy(inactive_desc.version, prev_ver);
    std::memset(inactive_desc.app_elf_sha256, prev_elf_byte, 32);
    stable_candidate();
    std::memcpy(body.data() + 0x30, "0.7.78", sizeof("0.7.78"));
    std::memset(body.data() + 0xb0, 0x22, 32);
    headers["X-OTA-Rollback"] = "previous-slot";
};
setup_previous_slot(ESP_OTA_IMG_VALID, ESP_OK, "0.7.78", 0x22);
assert(upload() == ESP_OK && http_status == 202 && ends == 1);
setup_previous_slot(ESP_OTA_IMG_UNDEFINED, ESP_ERR_NOT_FOUND, "0.7.78", 0x22);
assert(upload() == ESP_OK && http_status == 202 && ends == 1);
setup_previous_slot(ESP_OTA_IMG_VALID, ESP_OK, "0.7.78", 0x22);
headers.erase("X-OTA-Rollback");
assert(upload() == ESP_FAIL && http_status == 400 && begins == 0);
setup_previous_slot(ESP_OTA_IMG_VALID, ESP_OK, "0.7.78", 0x22);
headers["X-OTA-Rollback"] = "bogus";
assert(upload() == ESP_FAIL && http_status == 409 && begins == 0);
setup_previous_slot(ESP_OTA_IMG_INVALID, ESP_OK, "0.7.78", 0x22);
assert(upload() == ESP_FAIL && http_status == 409 && begins == 0 &&
       response.find("previous_slot_unavailable") != std::string::npos);
setup_previous_slot(ESP_OTA_IMG_NEW, ESP_OK, "0.7.78", 0x22);
assert(upload() == ESP_FAIL && http_status == 409 && begins == 0);
setup_previous_slot(ESP_OTA_IMG_VALID, ESP_OK, "0.7.78", 0x99);
assert(upload() == ESP_FAIL && http_status == 400 && begins == 0);
setup_previous_slot(ESP_OTA_IMG_VALID, ESP_OK, "0.7.78-dev", 0x22);
assert(upload() == ESP_FAIL && http_status == 409 && begins == 0);

// begin_stable_inhibit() refuses moving drives without asserting inhibit, holds inhibit when
// stationary until end_stable_inhibit(), and install_stable(..., true) releases or retains it.
prepare_stable();
observation.garage.state = DoorState::Closing;
assert(std::strcmp(ota::begin_stable_inhibit(), "update_blocked") == 0);
assert(!ota::busy() && !barrier_held && !observation.transport.ulp.inhibited);

prepare_stable();
assert(ota::begin_stable_inhibit() == nullptr);
assert(ota::busy() && barrier_held && observation.transport.ulp.inhibited);
assert(!ota::try_management() && upload() == ESP_FAIL);
ota::end_stable_inhibit();
assert(!ota::busy() && !barrier_held && !observation.transport.ulp.inhibited);

prepare_stable();
assert(ota::begin_stable_inhibit() == nullptr);
StableSource bad_inhibit_offer;
auto         wrong_ver = signed_offer();
std::strcpy(wrong_ver.version, "0.2.22");
assert(!ota::install_stable(bad_inhibit_offer.input(), wrong_ver, 0x12345678,
                            stable_session.c_str(), authorized, true));
assert(bad_inhibit_offer.closes == 1 && !ota::busy() && !barrier_held &&
       !observation.transport.ulp.inhibited);

prepare_stable();
assert(ota::begin_stable_inhibit() == nullptr);
StableSource valid_inhibit_source;
assert(ota::install_stable(valid_inhibit_source.input(), signed_offer(), 0x12345678,
                           stable_session.c_str(), authorized, true));
assert(valid_inhibit_source.closes == 1 && valid_inhibit_source.inhibited_on_close);
assert(ends == 1 && ota::busy() && barrier_held && observation.transport.ulp.inhibited);
commit_boot();
candidate_boot(0, "0.2.21");
assert(ota::pending.load() && ota::approved_boot && barrier_held);
for (uint64_t t = 1000; t <= 32000; t += 250) healthy_tick(t);
assert(confirmations == 1 && !ota::pending.load() && !barrier_held);
#endif

reset();
source_proof();
observation.counters.crc_errors = 1;
assert(upload() == ESP_FAIL && begins == 0);
ulp_update::observe_crc();
clock_ms += 9'999;
live_ulp(1, 1100);
ulp_update::observe_crc();
assert(!ulp_update::eligible(ota::previous_restart));
++clock_ms;
live_ulp(1, 1101);
healthy_tick(clock_ms);
assert(ulp_update::eligible(ota::previous_restart));
assert(upload() == ESP_OK);
assert(hcp_ulp_ota_watermarks.upload.count == 1);
commit_boot();
candidate_boot(1);
assert(ota::approved_boot);
for (uint64_t t = 1000; t <= 32000; t += 250) healthy_tick(t);
assert(confirmations == 1 && !ota::pending.load());

reset();
source_proof();
assert(upload() == ESP_OK);
clock_ms += 1600;
refresh_ulp();
try {
    ota::poll();
    assert(false);
} catch (const Restart&) {}
assert(restarts == 1);
hcp_ulp_ota_watermarks.upload = {}; // Compatible with a zero-CRC legacy sender.
candidate_boot();
assert(ota::pending.load() && ota::approved_boot && ota::require_protocol && barrier_held);
assert(hcp_ulp_flash_receipt.elf[0] == 0x11 &&
       hcp_ulp_update_receipt.state == ulp::continuation::Probation);
supervision_ok = false;
healthy_tick(1000);
assert(confirmations == 0 && (ota::current_attempt.issues & ota::SupervisionReserve));
supervision_ok = true;
for (uint64_t t = 2000; t <= 32000; t += 250) healthy_tick(t);
assert(confirmations == 1 && !ota::pending.load() && !barrier_held);
assert(hcp_ulp_update_receipt.state == ulp::continuation::Confirmed);
assert(ulp_update::eligible({})); // The new image has completed its own real OTA probation.
reset(true);
running    = &part1;
boot_state = ESP_OTA_IMG_VALID;
std::memset(description.app_elf_sha256, 0x22, 32);
live_ulp(3, 3000);
ota::initialize();
assert(ulp_update::eligible({})); // A normal same-image reset preserves accepted evidence.

reset();
source_proof();
assert(upload() == ESP_OK);
commit_boot();
candidate_boot();
healthy_tick(1000);
++observation.counters.crc_errors;
healthy_tick(31000);
assert(confirmations == 0 && (ota::current_attempt.issues & ota::UlpContinuity));
try {
    healthy_tick(61000);
    assert(false);
} catch (const Restart&) {}
assert(rollbacks == 1 && hcp_ulp_update_receipt.state == ulp::continuation::Failed);
reset(true);
boot_state = ESP_OTA_IMG_VALID;
live_ulp(3, 3000);
observation.counters.crc_errors = 1;
ota::initialize();
assert(ota::boot_ok.load() && !ota::pending.load() && !ulp_update::eligible({}));
assert(hcp_ulp_flash_receipt.state == ulp::flash::Passed);
assert(ota::previous_attempt.stage == 3);
httpd_req_t requalify_request{};
headers["X-Confirm-ULP-Flash"] = "FLASH";
headers["X-ULP-Mode"]          = "development";
headers["X-ULP-Nonce"]         = "10203040";
ota::probe_ulp_flash(&requalify_request, std::string(32, 'a').c_str(), authorized);
assert(http_status == 409 && hcp_ulp_flash_receipt.state == ulp::flash::Passed);
ota::previous_restart = {0x55525031, 42, 7, {}, 0};
std::memcpy(ota::previous_restart.elf, description.app_elf_sha256, 32);
ota::previous_restart.check    = ulp::restart_check(ota::previous_restart);
hcp_ulp_ota_watermarks.restart = ulp::watermark(7, 42, 1);
ota::probe_ulp_flash(&requalify_request, std::string(32, 'a').c_str(), authorized);
assert(http_status == 202 && flash_probe::queued == 1 &&
       hcp_ulp_update_receipt.state == ulp::continuation::Empty);
// Warm attachment where the ULP owner acknowledges motion inhibition before HP observes
// its first fresh status reply: keep inhibition active while waiting within the bounded
// interval, confirm once fresh status arrives, and fail on timeout or lost continuity.
{
    auto warm_boot_without_status = [&] {
        reset();
        source_proof();
        assert(upload() == ESP_OK);
        commit_boot();
        reset(true);
        running    = &part1;
        boot_state = ESP_OTA_IMG_PENDING_VERIFY;
        std::strcpy(description.version, "0.2.21-dev");
        std::memset(description.app_elf_sha256, 0x22, 32);
        live_ulp(2, 2000);
        observation.transport.ulp.last_status_us = 0; // Inhibit ACK precedes first fresh reply.
        ota::initialize();
    };
    auto tick_without_status = [&](uint64_t at) {
        clock_ms                 = at;
        observation.published_us = clock_ms * 1000;
        refresh_ulp();
        observation.transport.ulp.last_status_us = 0;
        ota::publish_health({clock_ms, true, true, false, false, 180000, 131072, 8000});
        ota::poll();
    };
    // 1. Fresh status arrives within the bounded interval -> probation succeeds and confirms.
    warm_boot_without_status();
    assert(ota::pending.load() && ota::approved_boot && barrier_held &&
           observation.transport.ulp.inhibited);
    assert(hcp_ulp_update_receipt.state == ulp::continuation::Probation);
    tick_without_status(1500);
    assert((ota::current_attempt.issues & ota::HcpProtocol) &&
           !(ota::current_attempt.issues & ota::UlpContinuity) && barrier_held);
    assert(hcp_ulp_update_receipt.state == ulp::continuation::Probation &&
           !ota::probation.tracking);
    tick_without_status(2500);
    assert((ota::current_attempt.issues & ota::HcpProtocol) &&
           !(ota::current_attempt.issues & ota::UlpContinuity) && barrier_held);
    assert(hcp_ulp_update_receipt.state == ulp::continuation::Probation);
    for (uint64_t t = 2800; t <= 33500; t += 250) healthy_tick(t);
    assert(confirmations == 1 && !ota::pending.load() && !barrier_held &&
           hcp_ulp_update_receipt.state == ulp::continuation::Confirmed);

    // 2. Timeout before any fresh status reply -> fail continuity and roll back.
    warm_boot_without_status();
    assert(ota::pending.load() && ota::approved_boot && barrier_held);
    tick_without_status(3999);
    assert(!(ota::current_attempt.issues & ota::UlpContinuity) &&
           hcp_ulp_update_receipt.state == ulp::continuation::Probation);
    tick_without_status(4000);
    assert((ota::current_attempt.issues & ota::UlpContinuity) &&
           hcp_ulp_update_receipt.state == ulp::continuation::Failed);
    healthy_tick(4500);
    assert((ota::current_attempt.issues & ota::UlpContinuity) && confirmations == 0);
    try {
        healthy_tick(61000);
        assert(false);
    } catch (const Restart&) {}
    assert(rollbacks == 1 && hcp_ulp_update_receipt.state == ulp::continuation::Failed);

    // 3. Proven continuity loss (CRC increase) before timeout -> fail immediately.
    warm_boot_without_status();
    assert(ota::pending.load() && ota::approved_boot && barrier_held);
    ++observation.counters.crc_errors;
    tick_without_status(1500);
    assert((ota::current_attempt.issues & ota::UlpContinuity) &&
           hcp_ulp_update_receipt.state == ulp::continuation::Failed);

    // 4. Dual-core TOCTOU protection: if the first fresh status reply arrives immediately after
    // the single snapshot sampled in ota::initialize() or ota::poll(), continuity is evaluated
    // atomically from that snapshot and never falsely fails.
    reset();
    source_proof();
    assert(upload() == ESP_OK);
    commit_boot();
    reset(true);
    running    = &part1;
    boot_state = ESP_OTA_IMG_PENDING_VERIFY;
    std::strcpy(description.version, "0.2.21-dev");
    std::memset(description.app_elf_sha256, 0x22, 32);
    live_ulp(2, 2000);
    observation.transport.ulp.last_status_us = 0;
    // Read #1 happens in ulp_update::initialize(); read #2 is probation_continuity() in
    // ota::initialize(). Flipping last_status_us right after read #2 would poison a 2-read check.
    flip_status_after_read = observation_reads + 2;
    flip_status_value_us   = clock_ms * 1000;
    ota::initialize();
    assert(ota::pending.load() && ota::approved_boot && barrier_held &&
           hcp_ulp_update_receipt.state == ulp::continuation::Probation);
    assert(observation.transport.ulp.last_status_us == clock_ms * 1000);

    // Same atomic snapshot check during ota::poll(): read #1 is observe_crc(), read #2 is bus in
    // ota::poll(). Flipping last_status_us right after read #2 must not re-read or fail continuity.
    clock_ms                 = 1500;
    observation.published_us = clock_ms * 1000;
    refresh_ulp();
    observation.transport.ulp.last_status_us = 0;
    const auto reads_before_poll             = observation_reads;
    flip_status_after_read                   = reads_before_poll + 2;
    flip_status_value_us                     = clock_ms * 1000;
    ota::publish_health({clock_ms, true, true, false, false, 180000, 131072, 8000});
    ota::poll();
    assert(observation_reads == reads_before_poll + 2);
    assert((ota::current_attempt.issues & ota::HcpProtocol) &&
           !(ota::current_attempt.issues & ota::UlpContinuity) &&
           hcp_ulp_update_receipt.state == ulp::continuation::Probation);
    assert(observation.transport.ulp.last_status_us == clock_ms * 1000);
    for (uint64_t t = 1750; t <= 32500; t += 250) healthy_tick(t);
    assert(confirmations == 1 && !ota::pending.load() && !barrier_held &&
           hcp_ulp_update_receipt.state == ulp::continuation::Confirmed);
}
// Corrupt retained context, a missing ticket and an unchanged HP epoch cannot
// authorize the candidate merely because the signed app is pending.
for (unsigned scenario = 0; scenario < 3; ++scenario) {
    reset();
    source_proof();
    assert(upload() == ESP_OK);
    commit_boot();
    if (scenario == 0) ++hcp_ulp_update_receipt.check;
    if (scenario == 1) ota::ticket.magic = 0;
    reset(true);
    running    = &part1;
    boot_state = ESP_OTA_IMG_PENDING_VERIFY;
    std::memcpy(description.version, "0.2.21-dev", sizeof("0.2.21-dev"));
    std::memset(description.app_elf_sha256, 0x22, 32);
    live_ulp(scenario == 2 ? 1 : 2, 2000);
    ota::initialize();
    assert(!ota::approved_boot);
    healthy_tick(1000);
    healthy_tick(31000);
    assert(confirmations == 0 && ota::pending.load());
}
// A setter can change boot selection and still report a failure. Recovery
// must invalidate only the unbooted candidate, never the running valid slot.
reset();
source_proof();
assert(upload() == ESP_OK);
select_then_error = true;
clock_ms += 1600;
refresh_ulp();
ota::poll();
assert(ota::recovery_inhibits_motion() && !ota::busy() && restarts == 0);
assert(selected_boot == &part1 && running == &part0 && boot_restores == 0);
assert(std::strcmp(ota::admission_block(), "boot_selection_recovery_required") == 0);
httpd_req_t boot_recovery{};
headers["X-Confirm-OTA-Recovery"] = "RESTORE";
invalidate_fails                  = true;
assert(ota::recover_boot_selection(&boot_recovery, std::string(32, 'a').c_str(), authorized) ==
       ESP_FAIL);
assert(selected_boot == &part1 && ota::recovery_inhibits_motion());
invalidate_fails = false;
assert(ota::recover_boot_selection(&boot_recovery, std::string(32, 'a').c_str(), authorized) ==
       ESP_OK);
assert(boot_restores == 1 && selected_boot == &part0 && !ota::recovery_inhibits_motion());

// Exercise two confirmed updates over the production HTTP handler with SDK adapters.
auto boot_ulp = [&](const esp_partition_t* slot, const char* version, uint8_t identity,
                    unsigned epoch, esp_ota_img_states_t state) {
    reset(true);
    running    = slot;
    boot_state = state;
    std::memcpy(description.version, version, std::strlen(version) + 1);
    std::memset(description.app_elf_sha256, identity, 32);
    live_ulp(epoch, 2000 + epoch * 1000);
    ota::initialize();
};
auto stage_next = [&] {
    std::memcpy(body.data() + 0x30, "0.2.22-dev", 11);
    std::memset(body.data() + 0xb0, 0x33, 32);
    headers.erase("X-OTA-Bench");
    headers["X-OTA-Mode"]  = "development";
    headers["X-OTA-Guard"] = "ulp-continuation";
    headers["X-ULP-Nonce"] = "56781234";
};
reset();
source_proof();
disconnected_during_upload = true;
assert(upload() == ESP_FAIL && aborts == 1 && selections == 0);
assert(hcp_ulp_update_receipt.state == ulp::continuation::Retryable);
disconnected_during_upload = false;
position                   = 0;
headers["X-ULP-Nonce"]     = "12345679";
assert(upload() == ESP_OK);
commit_boot();
boot_ulp(&part1, "0.2.21-dev", 0x22, 2, ESP_OTA_IMG_PENDING_VERIFY);
reset_after_confirmation = true;
try {
    for (uint64_t time = 1000; time <= 32000; time += 250) healthy_tick(time);
    assert(false);
} catch (const Restart&) {}
assert(boot_state == ESP_OTA_IMG_VALID &&
       hcp_ulp_update_receipt.state == ulp::continuation::CommitReady);
boot_ulp(&part1, "0.2.21-dev", 0x22, 3, ESP_OTA_IMG_VALID);
assert(ota::phase.load() == ota::Phase::Confirmed && !ota::admission_block());
stage_next();
assert(upload() == ESP_OK);
commit_boot();
boot_ulp(&part0, "0.2.22-dev", 0x33, 4, ESP_OTA_IMG_PENDING_VERIFY);
++observation.counters.crc_errors;
try {
    healthy_tick(61000);
    assert(false);
} catch (const Restart&) {}
assert(rollbacks == 1 && confirmations == 0);
boot_ulp(&part1, "0.2.21-dev", 0x22, 5, ESP_OTA_IMG_VALID);
assert(!ota::pending.load() && running == &part1 && ota::admission_block());
// The public requalification entry point retires the old proof only after
// the signed original established a fresh same-image restart.
ota::previous_restart = {0x55525031, 42, 7, {}, 0};
std::memcpy(ota::previous_restart.elf, description.app_elf_sha256, 32);
ota::previous_restart.check    = ulp::restart_check(ota::previous_restart);
hcp_ulp_ota_watermarks.restart = ulp::watermark(7, 42, 0);
headers["X-Confirm-ULP-Flash"] = "FLASH";
headers["X-ULP-Mode"]          = "development";
headers["X-ULP-Nonce"]         = "87654322";
assert(ota::probe_ulp_flash(&requalify_request, std::string(32, 'a').c_str(), authorized) ==
       ESP_OK);
assert(hcp_ulp_update_receipt.state == ulp::continuation::Empty);
// The real scratch driver's independent fixture tests all write/erase/readback.
const auto restart = ota::previous_restart;
source_proof();
ota::previous_restart = restart;
live_ulp(5, 7000);
flash_probe::outcome = 1;
ota::poll();
stage_next();
assert(upload() == ESP_OK);
commit_boot();
boot_ulp(&part0, "0.2.22-dev", 0x33, 6, ESP_OTA_IMG_PENDING_VERIFY);
for (uint64_t time = 1000; time <= 32000; time += 250) healthy_tick(time);
assert(confirmations == 1 && ota::phase.load() == ota::Phase::Confirmed && running == &part0);
std::puts("Two successive OTA confirmations: interrupted transfer, commit reset, rollback, "
          "remote requalification and next confirmation passed (SDK adapters)");

// Both HTTP and the MCP serializer must retain capacity for maximal counters.
std::memset(ota::current_attempt.elf, 0xff, 32);
ota::current_attempt.uptime_ms = ota::current_attempt.issues = ota::current_attempt.last_issues =
    UINT32_MAX;
ota::current_attempt.interruptions          = ota::current_attempt.healthy_ms =
    ota::current_attempt.longest_healthy_ms = UINT32_MAX;
ota::current_attempt.minimum_free = ota::current_attempt.minimum_largest = UINT32_MAX;
ota::current_attempt.sdk_error                                           = INT32_MIN;
ota::previous_attempt                                                    = ota::current_attempt;
ota::previous_attempt.magic                                              = 0x534d4f44;
ota::previous_attempt.schema                                             = 1;
ota::previous_attempt.stage                                              = UINT32_MAX;
ota::previous_attempt.check =
    ota::report_crc(&ota::previous_attempt, offsetof(ota::AttemptReport, check));
ota::received.store(UINT32_MAX);
ota::total.store(UINT32_MAX);
ota::phase.store(ota::Phase::AwaitingPause);
std::memset(ota::message, 'a', 95);
ota::message[95] = 0;
std::memset(ota::image_sha, 'f', 64);
ota::image_sha[64] = 0;
auto maximal       = ulp_update::snapshot();
maximal.state      = ulp::continuation::Empty;
maximal.nonce = maximal.cookie = maximal.root_nonce = maximal.gap = maximal.scans = UINT32_MAX;
ulp_update::publish(maximal);
char      maximal_status[2048]{};
const int maximal_bytes = ota::build_status_json(maximal_status, sizeof(maximal_status));
assert(maximal_bytes > 0 && static_cast<size_t>(maximal_bytes) < sizeof(maximal_status));
std::printf("ULP OTA maximal status: %d bytes, MCP/HTTP bounds passed\n", maximal_bytes);

// Disconnected AtomS3 Lite OTA (cold-unplugged and hot-unplugged after >= 5 s silence).
auto disconnected_ulp = [&](uint64_t at_ms, bool saw_bus_before = false) {
    bus_silent                   = true;
    clock_ms                     = at_ms;
    observation                  = {};
    observation.responder_ready  = false;
    observation.published_us     = clock_ms * 1000;
    observation.stack_free_bytes = 1800;
    observation.transport.ulp    = {true, true, 7, 1, 322};
    if (saw_bus_before) {
        observation.garage.bus_seen             = true;
        observation.garage.last_bus_us          = 1000 * 1000;
        observation.counters.status_polls       = 42;
        observation.transport.replies           = 42;
        observation.counters.scan_polls         = 1;
        observation.transport.ulp.control_epoch = 1;
        observation.transport.ulp.inhibited     = false; // Stale LP state from before unplug.
    }
    ota::publish_health({clock_ms, true, true, false, false, 180000, 131072, 8000});
};
auto disconnected_headers = [&] {
    headers.erase("X-OTA-Bench");
    headers["X-OTA-Mode"]  = "development";
    headers["X-OTA-Guard"] = "ulp-continuation";
    headers["X-ULP-Nonce"] = "2468ace0";
};

// 1. Cold-disconnected before 5 s is transiently blocked; at >= 5 s (even with floating-pin
// framing/parity/CRC noise) it is admitted for LAN & Stable OTA while fault_recovery_ready stays
// false.
reset();
disconnected_ulp(4999);
disconnected_headers();
assert(std::strcmp(ota::admission_block(), "ulp_bus_quiet_observation_incomplete") == 0);
assert(upload() == ESP_FAIL && begins == 0);
disconnected_ulp(5000);
observation.transport.frame_errors  = 4;
observation.transport.parity_errors = 2;
observation.counters.crc_errors     = 7;
assert(ota::admission_block() == nullptr);
ota::activity.store(3);
assert(!ota::fault_recovery_ready(observation));
ota::activity.store(0);
assert(upload() == ESP_OK && http_status == 202 && ends == 1);
assert(hcp_ulp_update_receipt.magic == ulp::continuation::disconnected_magic);
commit_boot();
reset(true);
running    = &part1;
boot_state = ESP_OTA_IMG_PENDING_VERIFY;
std::memcpy(description.version, "0.2.21-dev", sizeof("0.2.21-dev"));
std::memset(description.app_elf_sha256, 0x22, 32);
disconnected_ulp(1000);
ota::initialize();
assert(ota::pending.load() && ota::approved_boot && !ota::require_protocol &&
       ulp_update::disconnected_boot());
for (uint64_t t = 1000; t <= 32000; t += 250) healthy_tick(t);
assert(confirmations == 1 && !ota::pending.load() && ota::phase.load() == ota::Phase::Confirmed &&
       hcp_ulp_update_receipt.state == ulp::continuation::Confirmed);

#ifdef SUPRAMATIC_STABLE_OTA
// 2. Stable HTTPS OTA (begin_stable_inhibit, stream_probe_health, install_stable) works when
// disconnected.
reset();
disconnected_ulp(5000);
stable_candidate();
assert(ota::begin_stable_inhibit() == nullptr);
assert(ota::stream_probe_health());
StableSource disconnected_stable;
assert(ota::install_stable(disconnected_stable.input(), signed_offer(), 0x3579bdf1,
                           stable_session.c_str(), authorized, true));
assert(ends == 1 && hcp_ulp_update_receipt.magic == ulp::continuation::disconnected_magic);
commit_boot();
reset(true);
running    = &part1;
boot_state = ESP_OTA_IMG_PENDING_VERIFY;
std::memcpy(description.version, "0.2.21", sizeof("0.2.21"));
std::memset(description.app_elf_sha256, 0x22, 32);
disconnected_ulp(1000);
ota::initialize();
for (uint64_t t = 1000; t <= 32000; t += 250) healthy_tick(t);
assert(confirmations == 1 && ota::phase.load() == ota::Phase::Confirmed);
#endif

// 3. Hot-unplugged board with stale u.inhibited=false must wait bus_max_age_us + 5 s; a brief
// glitch resets the quiet window; once settled, upload + probation succeed.
reset();
disconnected_ulp(2500, true);
disconnected_headers();
ota::poll();
assert(std::strcmp(ota::admission_block(), "ulp_bus_quiet_observation_incomplete") == 0);
healthy_tick(3000); // Quiet window starts at 3000 ms (2 s after last_bus_us=1000 ms).
assert(std::strcmp(ota::admission_block(), "ulp_bus_quiet_observation_incomplete") == 0);
healthy_tick(7999); // 4999 ms quiet < 5000 ms.
assert(std::strcmp(ota::admission_block(), "ulp_bus_quiet_observation_incomplete") == 0);
// Brief drive glitch resets quiet window.
observation.responder_ready              = true;
observation.garage.last_bus_us           = 7999 * 1000;
observation.transport.ulp.last_status_us = 7999 * 1000;
healthy_tick(7999);
observation.responder_ready              = false;
observation.transport.ulp.last_status_us = 0;
healthy_tick(10000); // New quiet window starts at 10000 ms.
assert(std::strcmp(ota::admission_block(), "ulp_bus_quiet_observation_incomplete") == 0);
healthy_tick(15000);
assert(ota::admission_block() == nullptr);
assert(upload() == ESP_OK && http_status == 202 && ends == 1);

// 4. Hostile reconnect during disconnected upload aborts immediately; hostile reconnect during
// probation fails continuity and rolls back.
reset();
disconnected_ulp(5000);
disconnected_headers();
on_delay = [&] {
    if (position >= ota::app_prefix_bytes + 512) ++observation.counters.accepted_requests;
};
receive_delay_ms = 1;
assert(upload() == ESP_FAIL && selections == 0 &&
       hcp_ulp_update_receipt.state == ulp::continuation::Failed);
reset();
disconnected_ulp(5000);
disconnected_headers();
assert(upload() == ESP_OK && http_status == 202);
commit_boot();
reset(true);
running    = &part1;
boot_state = ESP_OTA_IMG_PENDING_VERIFY;
std::memcpy(description.version, "0.2.21-dev", sizeof("0.2.21-dev"));
std::memset(description.app_elf_sha256, 0x22, 32);
disconnected_ulp(1000);
ota::initialize();
healthy_tick(1000);
++observation.counters.status_polls;
healthy_tick(2000);
assert(hcp_ulp_update_receipt.state == ulp::continuation::Failed);
try {
    healthy_tick(61000);
    assert(false);
} catch (const Restart&) {}
assert(rollbacks == 1 && confirmations == 0);

// 5. Reconnecting to a live drive after confirmed disconnected OTA keeps live OTA blocked until
// /debug/ulp/restart + /debug/ulp/flash run and retire the disconnected receipt.
reset();
disconnected_ulp(5000);
disconnected_headers();
assert(upload() == ESP_OK);
commit_boot();
reset(true);
running    = &part1;
boot_state = ESP_OTA_IMG_PENDING_VERIFY;
std::memcpy(description.version, "0.2.21-dev", sizeof("0.2.21-dev"));
std::memset(description.app_elf_sha256, 0x22, 32);
disconnected_ulp(1000);
ota::initialize();
for (uint64_t t = 1000; t <= 32000; t += 250) healthy_tick(t);
assert(confirmations == 1);
bus_silent = false;
live_ulp(5, 2000);
assert(std::strcmp(ota::admission_block(), "ulp_evidence_or_live_continuity_missing") == 0);
ota::previous_restart = {0x55525031, 77, 7, {}, 0};
std::memcpy(ota::previous_restart.elf, description.app_elf_sha256, 32);
ota::previous_restart.check    = ulp::restart_check(ota::previous_restart);
hcp_ulp_ota_watermarks.restart = ulp::watermark(7, 77, 0);
headers["X-Confirm-ULP-Flash"] = "FLASH";
headers["X-ULP-Mode"]          = "development";
headers["X-ULP-Nonce"]         = "87654323";
assert(ota::probe_ulp_flash(&requalify_request, std::string(32, 'a').c_str(), authorized) ==
       ESP_OK);
assert(hcp_ulp_update_receipt.state == ulp::continuation::Empty);

// 6. Boot selection recovery works in disconnected mode, and ULP/scratch faults stay blocked.
reset();
disconnected_ulp(5000);
disconnected_headers();
assert(upload() == ESP_OK);
select_then_error = true;
clock_ms += 1600;
refresh_ulp();
ota::poll();
assert(std::strcmp(ota::admission_block(), "boot_selection_recovery_required") == 0);
headers["X-Confirm-OTA-Recovery"] = "RESTORE";
assert(ota::recover_boot_selection(&boot_recovery, std::string(32, 'a').c_str(), authorized) ==
       ESP_OK);
assert(selected_boot == &part0 && !ota::recovery_inhibits_motion());

reset();
disconnected_ulp(5000);
observation.transport.ulp.pin_faults = 1;
assert(std::strcmp(ota::admission_block(), "ulp_evidence_or_live_continuity_missing") == 0);
observation.transport.ulp.pin_faults = 0;
hcp_ulp_flash_receipt.magic          = 0x55465031;
hcp_ulp_flash_receipt.state          = ulp::flash::Failed;
hcp_ulp_flash_receipt.error          = ulp::flash::Dirty;
hcp_ulp_flash_receipt.nonce          = 9;
hcp_ulp_flash_receipt.cookie         = 7;
std::memcpy(hcp_ulp_flash_receipt.elf, description.app_elf_sha256, 32);
hcp_ulp_flash_receipt.check = ulp::flash::checksum(hcp_ulp_flash_receipt);
assert(std::strcmp(ota::admission_block(), "ulp_evidence_or_live_continuity_missing") == 0);

// 7. Live qualification/OTA followed by hot-unplug retires the stale Passed flash proof on
// disconnected admission so candidate boot does not latch Error::Identity.
reset();
source_proof();
assert(!flash_probe::available() && !flash_probe::faulted());
disconnected_ulp(1000, true);
ota::poll();
healthy_tick(3000);
healthy_tick(8000);
assert(ota::admission_block() == nullptr);
assert(upload() == ESP_OK && http_status == 202 && ends == 1);
assert(flash_probe::available());
commit_boot();
reset(true);
running    = &part1;
boot_state = ESP_OTA_IMG_PENDING_VERIFY;
std::memcpy(description.version, "0.2.21-dev", sizeof("0.2.21-dev"));
std::memset(description.app_elf_sha256, 0x22, 32);
disconnected_ulp(1000);
observation.counters.scan_polls   = 1;
observation.counters.status_polls = observation.transport.replies = 42;
refresh_ulp();
ota::initialize();
assert(!flash_probe::faulted() && !ota::recovery_inhibits_motion());
for (uint64_t t = 1000; t <= 32000; t += 250) healthy_tick(t);
assert(confirmations == 1 && !flash_probe::faulted() && flash_probe::available() &&
       !ota::recovery_inhibits_motion());

// 8. A corrupted/faulted scratch-flash receipt during disconnected boot fails probation
// continuity (rolling back) and blocks begin_stable_inhibit().
reset();
disconnected_ulp(5000);
disconnected_headers();
assert(upload() == ESP_OK && http_status == 202);
commit_boot();
reset(true);
running    = &part1;
boot_state = ESP_OTA_IMG_PENDING_VERIFY;
std::memcpy(description.version, "0.2.21-dev", sizeof("0.2.21-dev"));
std::memset(description.app_elf_sha256, 0x22, 32);
hcp_ulp_flash_receipt.magic  = 0x55465031;
hcp_ulp_flash_receipt.state  = ulp::flash::Passed;
hcp_ulp_flash_receipt.cookie = 7;
hcp_ulp_flash_receipt.nonce  = 19;
std::memset(hcp_ulp_flash_receipt.elf, 0x11, 32); // Mismatched ELF triggers Error::Identity.
hcp_ulp_flash_receipt.check = ulp::flash::checksum(hcp_ulp_flash_receipt);
disconnected_ulp(1000);
ota::initialize();
assert(flash_probe::faulted() && ota::recovery_inhibits_motion());
assert(ulp_update::probation_continuity() == ulp_update::ProbationContinuity::Lost);
healthy_tick(1250);
assert(hcp_ulp_update_receipt.state == ulp::continuation::Failed);
try {
    healthy_tick(61000);
    assert(false);
} catch (const Restart&) {}
assert(rollbacks == 1 && confirmations == 0);
#ifdef SUPRAMATIC_STABLE_OTA
reset();
disconnected_ulp(5000);
hcp_ulp_flash_receipt.magic  = 0x55465031;
hcp_ulp_flash_receipt.state  = ulp::flash::Failed;
hcp_ulp_flash_receipt.error  = ulp::flash::Dirty;
hcp_ulp_flash_receipt.cookie = 7;
hcp_ulp_flash_receipt.nonce  = 23;
std::memcpy(hcp_ulp_flash_receipt.elf, description.app_elf_sha256, 32);
hcp_ulp_flash_receipt.check = ulp::flash::checksum(hcp_ulp_flash_receipt);
flash_probe::used           = true;
assert(std::strcmp(ota::begin_stable_inhibit(), "update_blocked") == 0);
#endif
std::puts("ULP OTA transaction: current-ELF root evidence, explicit guard, old-family refusal, "
          "zero drive ACKs, loss/signature/write aborts, reboot/epoch handoff, probation and "
          "rollback/no-replay passed");
{
    // Cold boot (no scratch-flash or restart proofs) with live healthy ULP allows fault recovery
    // while OTA upload still remains blocked.
    reset();
    running    = &part0;
    boot_state = ESP_OTA_IMG_VALID;
    live_ulp(1, 1000);
    ota::initialize();
    assert(!ulp_update::eligible(ota::previous_restart));
    assert(ota::try_fault_recovery(observation) && ota::fault_recovery_ready(observation));
    ota::activity.store(0);

    // After a failed OTA probation rollback (Failed continuation receipt on the confirmed slot),
    // OTA uploads remain blocked while fault recovery is permitted on healthy ULP continuity.
    reset();
    source_proof();
    assert(upload() == ESP_OK);
    commit_boot();
    candidate_boot();
    try {
        healthy_tick(61000);
        assert(false);
    } catch (const Restart&) {}
    assert(rollbacks == 1 && hcp_ulp_update_receipt.state == ulp::continuation::Failed);
    reset(true);
    running    = &part0;
    boot_state = ESP_OTA_IMG_VALID;
    live_ulp(3, 3000);
    ota::initialize();
    assert(ota::boot_ok.load() && !ota::pending.load() && ota::admission_block() != nullptr);
    assert(ota::try_fault_recovery(observation) && ota::fault_recovery_ready(observation));
    ota::activity.store(0);

    // Refusals: pending probation, moving door, unquiet CRC (allowed after 10 s quiet window),
    // Cancelling state, boot partition mismatch, Phase::Fault, active flash probe, and busy
    // management.
    ota::pending.store(true);
    assert(!ota::try_fault_recovery(observation));
    ota::pending.store(false);

    const auto boot_reads_before  = boot_partition_reads;
    const auto state_reads_before = partition_state_reads;
    observation.garage.state      = DoorState::Closing;
    assert(!ota::try_fault_recovery(observation));
    assert(boot_partition_reads == boot_reads_before &&
           partition_state_reads == state_reads_before);
    observation.garage.state = DoorState::Closed;

    observation.counters.crc_errors = 1;
    refresh_ulp();
    assert(!ota::try_fault_recovery(observation));
    ulp_update::observe_crc();
    clock_ms += 9'999;
    ++observation.counters.status_polls;
    refresh_ulp();
    ulp_update::observe_crc();
    assert(!ota::try_fault_recovery(observation));
    ++clock_ms;
    ++observation.counters.status_polls;
    refresh_ulp();
    ota::poll();
    assert(ota::try_fault_recovery(observation) && ota::fault_recovery_ready(observation));
    ota::activity.store(0);
    observation.counters.crc_errors = 0;

    auto cancelling  = ulp_update::snapshot();
    cancelling.state = ulp::continuation::Cancelling;
    ulp_update::publish(cancelling);
    assert(!ota::try_fault_recovery(observation));
    auto confirmed  = cancelling;
    confirmed.state = ulp::continuation::Confirmed;
    ulp_update::publish(confirmed);

    selected_boot = &part1;
    assert(!ota::try_fault_recovery(observation));
    selected_boot = &part0;

    ota::phase.store(ota::Phase::Fault);
    assert(!ota::try_fault_recovery(observation));
    ota::phase.store(ota::Phase::Idle);

    flash_probe::active = true;
    assert(!ota::try_fault_recovery(observation));
    flash_probe::active = false;

    assert(ota::try_management());
    assert(!ota::try_fault_recovery(observation));
    ota::end_management();

    std::puts(
        "ULP fault recovery: cold boot, post-rollback, CRC-quiet and boundary refusals passed");
}
