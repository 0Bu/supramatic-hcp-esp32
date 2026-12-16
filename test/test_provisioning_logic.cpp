#include "logic/http_body.hpp"
#include "logic/pairing_config.hpp"
#include "logic/setup_button.hpp"
#include "logic/setup_config.hpp"
#include "logic/setup_form.hpp"
#include "logic/status_led.hpp"
#include "logic/syslog_policy.hpp"
#include "logic/wifi_credentials.hpp"
#include "logic/wifi_rollback.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace {
std::size_t allocations = 0;
unsigned    checks      = 0;
unsigned    failures    = 0;
} // namespace

void* operator new(std::size_t size) {
    ++allocations;
    if (void* pointer = std::malloc(size == 0 ? 1 : size)) return pointer;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void  operator delete(void* pointer) noexcept { std::free(pointer); }
void  operator delete[](void* pointer) noexcept { std::free(pointer); }
void  operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void  operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

namespace {
#define CHECK(condition)                                                                           \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                   \
            ++failures;                                                                            \
        }                                                                                          \
    } while (false)

using namespace supramatic::setup;

void test_credentials() {
    using Error = WifiCredentialError;
    CHECK(wifi_credentials_error("garage", "") == Error::None);
    CHECK(wifi_credentials_error(" garage ", "12345678") == Error::None);
    CHECK(wifi_credentials_error(std::string(32, 's'), std::string(63, 'p')) == Error::None);
    CHECK(wifi_credentials_error(std::string(33, 's'), "12345678") == Error::SsidLength);
    CHECK(wifi_credentials_error("", "12345678") == Error::SsidLength);
    CHECK(wifi_credentials_error("garage", "1234567") == Error::PasswordLength);
    CHECK(wifi_credentials_error("garage", std::string(65, 'a')) == Error::PasswordLength);
    CHECK(wifi_credentials_error("garage", std::string(64, 'a')) == Error::None);
    CHECK(wifi_credentials_error("garage", std::string(64, 'A')) == Error::None);
    CHECK(wifi_credentials_error("garage", std::string(64, '0')) == Error::None);
    CHECK(wifi_credentials_error("garage", std::string(64, 'z')) == Error::RawPskNotHex);
    CHECK(!wifi_is_hex_psk("short"));
    constexpr char nul_ssid[]     = {'a', '\0', 'b'};
    constexpr char nul_password[] = {'1', '2', '3', '4', '\0', '6', '7', '8'};
    CHECK(wifi_credentials_error(std::string_view(nul_ssid, sizeof(nul_ssid)), "12345678") ==
          Error::EmbeddedNul);
    CHECK(wifi_credentials_error("garage", std::string_view(nul_password, sizeof(nul_password))) ==
          Error::EmbeddedNul);
    // Byte limits, not character counts: sixteen UTF-8 umlauts occupy 32 bytes.
    const std::string utf8_ssid = "äöüäöüäöüäöüäöüä";
    CHECK(utf8_ssid.size() == 32);
    CHECK(wifi_credentials_error(utf8_ssid, "12345678") == Error::None);
    CHECK(wifi_credentials_error(utf8_ssid + "ä", "12345678") == Error::SsidLength);
    CHECK(std::strlen(wifi_credentials_reason(Error::None)) == 0);
    for (const auto error : {Error::SsidLength, Error::EmbeddedNul, Error::PasswordLength,
                             Error::RawPskNotHex, static_cast<Error>(99)})
        CHECK(std::strlen(wifi_credentials_reason(error)) != 0);
}

void test_rollback() {
    CHECK(disco_class(0) == DiscoClass::None);
    for (const int reason : {15, 202, 204, 210, 211})
        CHECK(disco_class(reason) == DiscoClass::Auth);
    for (const int reason : {201, 212}) CHECK(disco_class(reason) == DiscoClass::ApAbsent);
    for (const int reason : {-1, 2, 3, 200, 65535}) CHECK(disco_class(reason) == DiscoClass::Other);
    CHECK(!wifi_boot_wake_connected(false, false));
    CHECK(!wifi_boot_wake_connected(true, false));
    CHECK(!wifi_boot_wake_connected(false, true));
    CHECK(wifi_boot_wake_connected(true, true));
    RollbackWatch watch{};
    CHECK(rollback_step(watch, DiscoClass::Auth, -1) == RollbackAction::Wait);
    CHECK(rollback_step(watch, DiscoClass::Auth, 29) == RollbackAction::Wait && watch.auth == 0);
    CHECK(rollback_step(watch, DiscoClass::Auth, 30) == RollbackAction::Wait && watch.auth == 1);
    CHECK(rollback_step(watch, DiscoClass::Other, 60) == RollbackAction::Wait && watch.auth == 0);
    CHECK(rollback_step(watch, DiscoClass::Auth, 90) == RollbackAction::Wait && watch.auth == 1);
    CHECK(rollback_step(watch, DiscoClass::Auth, 120) == RollbackAction::RollBack &&
          watch.auth == 2);
    for (unsigned i = 0; i < 1000; ++i)
        CHECK(rollback_step(watch, DiscoClass::Auth, 120) == RollbackAction::RollBack &&
              watch.auth == 2);
    for (const auto reason : {DiscoClass::None, DiscoClass::ApAbsent, DiscoClass::Other}) {
        watch = {};
        CHECK(rollback_step(watch, reason, 30) == RollbackAction::Wait);
        CHECK(rollback_step(watch, reason, 179) == RollbackAction::Wait);
        CHECK(rollback_step(watch, reason, 180) == RollbackAction::RollBack);
    }
}

void test_setup_authorization() {
    // Browser updates require a live home-network session; see test_lan_session.cpp.
    // The setup code is offered only before the first controller and outside a code rotation.
    CHECK(offer_setup_code(0, false));
    CHECK(!offer_setup_code(1, false));
    CHECK(!offer_setup_code(0, true));
    // Pages answer only their own address (Host header, or Origin without the scheme).
    CHECK(host_is_ip("192.0.2.1", "192.0.2.1"));
    CHECK(host_is_ip("192.0.2.1:80", "192.0.2.1"));
    CHECK(host_is_ip("198.51.100.23", "198.51.100.23"));
    CHECK(!host_is_ip("192.0.2.10", "192.0.2.1"));     // longer address with the same prefix
    CHECK(!host_is_ip("192.0.2.1:8080", "192.0.2.1")); // another port
    CHECK(!host_is_ip("192.0.2.1.evil.test", "192.0.2.1"));
    CHECK(!host_is_ip("evil.test", "198.51.100.23")); // DNS-rebound name
    CHECK(!host_is_ip("192.168.4", "192.0.2.1"));
    CHECK(!host_is_ip("", "192.0.2.1"));
    CHECK(!host_is_ip("", "")); // no station address yet
    constexpr auto own_name = "supramatic-hcp-esp32-ABCDEF123456.local";
    CHECK(host_is_lan("198.51.100.23:80", "198.51.100.23", own_name));
    CHECK(host_is_lan(own_name, "198.51.100.23", own_name));
    CHECK(host_is_lan("SUPRAMATIC-HCP-ESP32-abcdef123456.LOCAL.:80", "198.51.100.23", own_name));
    for (auto bad : {"supramatic-hcp-esp32-000000000000.local", "evil.local", "evil.test",
                     "supramatic-hcp-esp32-ABCDEF123456.local:8080",
                     "supramatic-hcp-esp32-ABCDEF123456.local/",
                     "user@"
                     "supramatic-hcp-esp32-ABCDEF123456.local",
                     "supramatic-hcp-esp32-ABCDEF123456.local.evil.test"})
        CHECK(!host_is_lan(bad, "198.51.100.23", own_name));
    CHECK(!host_is_lan(own_name, "198.51.100.23", ""));
    CHECK(!host_is_mdns("evil.local", "evil.local"));
}

// The button classifier: a debounced, dated hold; Setup at three seconds, Reset at five; each once.
void test_setup_button() {
    {
        ButtonState st;
        CHECK(button_update(st, true, 0) == ButtonEvent::None && !st.down);
        CHECK(button_update(st, true, 20) == ButtonEvent::None && !st.down);
        CHECK(button_update(st, true, 40) == ButtonEvent::None);
        CHECK(st.down && st.down_at_ms == 0); // confirmed, dated from its first sample
        CHECK(button_update(st, true, 2999) == ButtonEvent::None);
        CHECK(button_update(st, true, 3000) == ButtonEvent::Setup);
        CHECK(button_update(st, true, 3020) == ButtonEvent::None); // not again
        CHECK(button_update(st, true, 4999) == ButtonEvent::None);
        CHECK(button_update(st, true, 5000) == ButtonEvent::Reset);
        CHECK(button_update(st, true, 9000) == ButtonEvent::None); // no retry within the hold
    }
    // Released between the thresholds: Setup, then Aborted on the debounced release.
    {
        ButtonState st;
        int         resets = 0;
        for (uint64_t t = 0; t <= 4000; t += BUTTON_SAMPLE_MS)
            resets += button_update(st, true, t) == ButtonEvent::Reset;
        CHECK(resets == 0 && st.setup_done);
        CHECK(button_update(st, false, 4020) == ButtonEvent::None);
        CHECK(button_update(st, false, 4040) == ButtonEvent::None);
        CHECK(button_update(st, false, 4060) == ButtonEvent::Aborted);
        CHECK(!st.down && !st.setup_done);
    }
    // A short hold and a hold that reset release silently: nothing to abort.
    {
        ButtonState st;
        for (uint64_t t = 0; t <= 1000; t += BUTTON_SAMPLE_MS) button_update(st, true, t);
        int aborted = 0;
        for (uint64_t t = 1020; t <= 1060; t += BUTTON_SAMPLE_MS)
            aborted += button_update(st, false, t) == ButtonEvent::Aborted;
        ButtonState reset;
        for (uint64_t t = 0; t <= 5000; t += BUTTON_SAMPLE_MS) button_update(reset, true, t);
        for (uint64_t t = 5020; t <= 5060; t += BUTTON_SAMPLE_MS)
            aborted += button_update(reset, false, t) == ButtonEvent::Aborted;
        CHECK(aborted == 0);
    }
    // One stray released sample is bounce: the hold and its clock stay.
    {
        ButtonState st;
        for (uint64_t t = 0; t <= 1000; t += BUTTON_SAMPLE_MS) button_update(st, true, t);
        CHECK(button_update(st, false, 1020) == ButtonEvent::None && st.down);
        CHECK(button_update(st, true, 1040) == ButtonEvent::None && st.release_run == 0);
        CHECK(button_update(st, true, 3000) == ButtonEvent::Setup && st.down_at_ms == 0);
    }
    // A stall across both thresholds resets at once; one across Setup only reports Setup.
    {
        ButtonState st;
        for (uint64_t t = 0; t <= 40; t += BUTTON_SAMPLE_MS) button_update(st, true, t);
        CHECK(button_update(st, true, 6000) == ButtonEvent::Reset);
        CHECK(button_update(st, true, 6020) == ButtonEvent::None); // Setup is closed too
        ButtonState other;
        for (uint64_t t = 0; t <= 40; t += BUTTON_SAMPLE_MS) button_update(other, true, t);
        CHECK(button_update(other, true, 4000) == ButtonEvent::Setup);
    }
    // A contact that reads pressed in one or two of every three samples never starts a hold.
    for (const uint64_t period : {uint64_t(10), uint64_t(BUTTON_SAMPLE_MS)}) {
        for (const int pressed_of_three : {1, 2}) {
            ButtonState st;
            int         events    = 0;
            bool        ever_down = false;
            for (uint64_t i = 0; i * period <= 10000; ++i) {
                events += button_update(st, static_cast<int>(i % 3) < pressed_of_three,
                                        i * period) != ButtonEvent::None;
                ever_down = ever_down || st.down;
            }
            CHECK(events == 0 && !ever_down);
        }
    }
    // The boot gate needs three consecutive released samples and then stays open; a contact held
    // through boot with short bounces never produces an event.
    {
        ButtonBootGate gate;
        CHECK(!button_boot_gate_open(gate, true));
        CHECK(!button_boot_gate_open(gate, false));
        CHECK(!button_boot_gate_open(gate, false));
        CHECK(!button_boot_gate_open(gate, true)); // the run restarts
        CHECK(!button_boot_gate_open(gate, false));
        CHECK(!button_boot_gate_open(gate, false));
        CHECK(button_boot_gate_open(gate, false));
        CHECK(button_boot_gate_open(gate, true));
    }
    for (const uint64_t bounce : {uint64_t(1), uint64_t(2)}) {
        ButtonBootGate gate;
        ButtonState    st;
        int            events = 0;
        for (uint64_t t = 0; t <= 20000; t += BUTTON_SAMPLE_MS) {
            const bool pressed = t < 400 || t >= 400 + bounce * BUTTON_SAMPLE_MS;
            if (button_boot_gate_open(gate, pressed))
                events += button_update(st, pressed, t) != ButtonEvent::None;
        }
        CHECK(!gate.open && events == 0);
    }
    // Setup leaves two seconds to let go before the reset.
    CHECK(RESET_HOLD_MS - SETUP_HOLD_MS >= 2000);
    CHECK((BUTTON_PRESS_SAMPLES - 1) * BUTTON_SAMPLE_MS < SETUP_HOLD_MS);
}

// The LED: one phase per situation in a fixed priority, every shape distinct but solid.
void test_status_led() {
    namespace led = supramatic::led;
    using led::Inputs;
    using led::Override;
    using led::Phase;
    Inputs healthy;
    healthy.started = healthy.wifi_configured = healthy.wifi_connected = true;
    healthy.hap_ready = healthy.paired = healthy.bus_seen = true;
    CHECK(led::phase(healthy) == Phase::Healthy);
    Inputs stalled       = healthy;
    stalled.owner_age_ms = led::OWNER_MAX_AGE_MS;
    CHECK(led::phase(stalled) == Phase::Fault);
    stalled.identify = true;
    CHECK(led::phase(stalled) == Phase::Fault);
    stalled.button = Override::ResetArmed;
    CHECK(led::phase(stalled) == Phase::ResetArmed);
    stalled.button = Override::Resetting;
    CHECK(led::phase(stalled) == Phase::Resetting);
    Inputs in   = healthy;
    in.bus_seen = false;
    CHECK(led::phase(in) == Phase::BusDown);
    in.paired = false; // pairing pending outranks the missing bus
    CHECK(led::phase(in) == Phase::Unpaired);
    in.wifi_connected = false;
    CHECK(led::phase(in) == Phase::Connecting);
    in.wifi_connected = true;
    in.wifi_testing   = true;
    CHECK(led::phase(in) == Phase::Connecting);
    in.setup_open = true;
    CHECK(led::phase(in) == Phase::SetupOpen);
    in                 = healthy;
    in.wifi_configured = false; // no network and no setup AP
    CHECK(led::phase(in) == Phase::Fault);
    in         = healthy;
    in.started = false;
    CHECK(led::phase(in) == Phase::Off);
    in.fault = true; // a stopped HomeKit owner never published, and still shows the fault
    CHECK(led::phase(in) == Phase::Fault);
    in.setup_open = true;
    CHECK(led::phase(in) == Phase::Fault);
    in.identify = true;
    CHECK(led::phase(in) == Phase::Identify);
    in.button = Override::ResetArmed;
    CHECK(led::phase(in) == Phase::ResetArmed);
    in.button = Override::Resetting;
    CHECK(led::phase(in) == Phase::Resetting);

    const Phase all[] = {Phase::Resetting, Phase::ResetArmed, Phase::Identify,   Phase::Fault,
                         Phase::Off,       Phase::SetupOpen,  Phase::Connecting, Phase::Unpaired,
                         Phase::BusDown,   Phase::Healthy};
    for (const auto a : all) {
        CHECK(led::period_ms(led::pattern(a)) > 0);
        for (const auto b : all) {
            if (a == b) continue;
            const auto pa = led::pattern(a), pb = led::pattern(b);
            const bool same_shape = pa.pulses == pb.pulses && pa.on_ms == pb.on_ms &&
                                    pa.off_ms == pb.off_ms && pa.gap_ms == pb.gap_ms;
            const bool solids = (a == Phase::Healthy || a == Phase::Resetting) &&
                                (b == Phase::Healthy || b == Phase::Resetting);
            CHECK(!same_shape || solids);
        }
    }
    // Blips at the pulse boundaries: two red blips, then dark.
    const auto bus = led::pattern(Phase::BusDown);
    CHECK(led::lit(bus, 0) && led::lit(bus, 119) && !led::lit(bus, 120) && !led::lit(bus, 269));
    CHECK(led::lit(bus, 270) && led::lit(bus, 389) && !led::lit(bus, 390) && !led::lit(bus, 1389));
    CHECK(led::period_ms(bus) == 1540);
    const auto solid = led::pattern(Phase::Healthy);
    CHECK(led::lit(solid, 0) && led::lit(solid, 499));
    CHECK(!led::lit(led::pattern(Phase::Off), 0) &&
          led::period_ms(led::pattern(Phase::Off)) == 1000);
    CHECK(led::period_ms(led::Pattern{}) == 1000); // never 0: the renderer takes it modulo
    CHECK(led::pattern(Phase::Fault).pulses == 3 && led::pattern(Phase::Unpaired).pulses == 1);
    // Colours on the RGB pixel.
    CHECK(led::pattern(Phase::SetupOpen).b == 255 && led::pattern(Phase::SetupOpen).r == 0);
    CHECK(led::pattern(Phase::Healthy).g == 255 && led::pattern(Phase::Healthy).r == 0);
    CHECK(led::pattern(Phase::Fault).r == 255 && led::pattern(Phase::Fault).g == 0);
    CHECK(led::IDENTIFY_MS <= 5000); // HAP expects a short identify routine
}

void test_pairing_codes() {
    CHECK(pairing_code_valid("24681357"));
    CHECK(pairing_code_valid("01234567"));
    CHECK(pairing_code_valid("87654320"));
    for (const auto code : {"", "1234567", "123456789", "123-45-678", "1234567a", " 24681357",
                            "24681357 ", "12345678", "87654321"})
        CHECK(!pairing_code_valid(code));
    for (char repeated = '0'; repeated <= '9'; ++repeated)
        CHECK(!pairing_code_valid(std::string(8, repeated)));
    constexpr char nul_code[] = {'2', '4', '6', '\0', '1', '3', '5', '7'};
    CHECK(!pairing_code_valid(std::string_view(nul_code, sizeof(nul_code))));
}

bool same_form(const Form& a, const Form& b) {
    return a.present == b.present && std::memcmp(a.ssid, b.ssid, sizeof(a.ssid)) == 0 &&
           std::memcmp(a.password, b.password, sizeof(a.password)) == 0 &&
           std::memcmp(a.token, b.token, sizeof(a.token)) == 0 &&
           std::memcmp(a.confirm, b.confirm, sizeof(a.confirm)) == 0 && a.name == b.name;
}

// The three management actions: typed confirmation words and per-action field policy.
void test_form_actions() {
    Form form{};
    CHECK(parse_form("token=abcdef&confirm=ROTATE", form));
    CHECK(form_action_valid(FormAction::Rotate, form));
    CHECK(!form_action_valid(FormAction::Unpair, form));
    CHECK(!form_action_valid(FormAction::Syslog, form));
    CHECK(std::string_view(form_confirmation(FormAction::Rotate)) == "ROTATE");
    CHECK(std::string_view(form_confirmation(FormAction::Unpair)) == "UNPAIR");
    CHECK(std::string_view(form_confirmation(FormAction::Syslog)) == "SYSLOG");
    CHECK(std::string_view(form_confirmation(FormAction::MatterUnpair)) == "MUNPAIR");
    CHECK(std::string_view(form_confirmation(FormAction::MatterOpen)) == "MOPEN");

    CHECK(parse_form("token=abcdef&confirm=UNPAIR", form));
    CHECK(form_action_valid(FormAction::Unpair, form));
    CHECK(!form_action_valid(FormAction::Rotate, form));
    CHECK(!form_action_valid(FormAction::MatterUnpair, form));

    CHECK(parse_form("token=abcdef&confirm=MUNPAIR", form));
    CHECK(form_action_valid(FormAction::MatterUnpair, form));
    CHECK(!form_action_valid(FormAction::Unpair, form));
    CHECK(!form_action_valid(FormAction::MatterOpen, form));

    CHECK(parse_form("token=abcdef&confirm=MOPEN", form));
    CHECK(form_action_valid(FormAction::MatterOpen, form));
    CHECK(!form_action_valid(FormAction::MatterUnpair, form));

    // Syslog needs a server and may carry a port; the HomeKit actions reject both.
    CHECK(parse_form("token=abcdef&confirm=SYSLOG&server=198.51.100.5&port=514", form));
    CHECK(form_action_valid(FormAction::Syslog, form));
    CHECK(!form_action_valid(FormAction::Rotate, form));
    CHECK(parse_form("token=abcdef&confirm=SYSLOG&server=syslog.example.com&port=1514", form));
    CHECK(form_action_valid(FormAction::Syslog, form));
    {
        const std::string max_domain = std::string(63, 'a') + "." + std::string(63, 'b');
        CHECK(parse_form("token=abcdef&confirm=SYSLOG&server=" + max_domain + "&port=514", form));
        CHECK(form_action_valid(FormAction::Syslog, form));
        supramatic::syslog::Config cfg{};
        CHECK(supramatic::syslog::parse_config(form.server, form.port, cfg));
        CHECK(supramatic::syslog::valid_config(cfg));
        CHECK(!parse_form("token=abcdef&confirm=SYSLOG&server=" + max_domain + "c&port=514", form));
    }
    CHECK(parse_form("token=abcdef&confirm=ROTATE&server=198.51.100.5", form));
    CHECK(!form_action_valid(FormAction::Rotate, form));
    CHECK(!form_action_valid(FormAction::Syslog, form));
    CHECK(parse_form("token=abcdef&confirm=ROTATE&port=514", form));
    CHECK(!form_action_valid(FormAction::Rotate, form));
    CHECK(parse_form("token=abcdef&confirm=SYSLOG", form));
    CHECK(!form_action_valid(FormAction::Syslog, form)); // no target

    // Wi-Fi fields never belong to a management action, and the word must be typed exactly.
    CHECK(parse_form("token=abcdef&confirm=ROTATE&ssid=Garage", form));
    CHECK(!form_action_valid(FormAction::Rotate, form));
    CHECK(parse_form("token=abcdef&confirm=rotate", form));
    CHECK(!form_action_valid(FormAction::Rotate, form));
    CHECK(parse_form("token=abcdef", form));
    CHECK(!form_action_valid(FormAction::Rotate, form));
    CHECK(parse_form("token=abcdef&confirm=ROTATE+", form));
    CHECK(!form_action_valid(FormAction::Rotate, form));
}

void test_door_name() {
    constexpr auto prefix = "token=abcdef&confirm=NAME&name=";
    Form           form{};
    CHECK(parse_form(std::string(prefix) + "+%C2%A0Garage+Nord+%F0%9F%9A%97%E3%80%80+", form));
    CHECK(form_action_valid(FormAction::DoorName, form));
    CHECK(std::string_view(form.name.data()) == "Garage Nord 🚗");
    CHECK(parse_form(std::string(prefix) + "++", form));
    CHECK(form.has(Field::Name) && form_action_valid(FormAction::DoorName, form));
    CHECK(form.name == DoorCardName{});

    const std::string exact(door_name_max_bytes, 'A');
    CHECK(parse_form(std::string(prefix) + "+" + exact + "%20", form));
    CHECK(std::string_view(form.name.data()) == exact);
    const auto previous = form;
    for (const auto* invalid :
         {"%00", "Side%0ANorth", "%09North", "%7F", "%C2%85", "%E2%80%A8", "%80", "%C0%AF",
          "%E0%80%80", "%ED%A0%80", "%F4%90%80%80", "%F0%9F%9A", "A&name=B"}) {
        CHECK(!parse_form(std::string(prefix) + invalid, form));
        CHECK(same_form(form, previous));
    }
    CHECK(!parse_form(std::string(prefix) + exact + "é", form));
    CHECK(same_form(form, previous));
    CHECK(parse_form("token=abcdef&confirm=NAME", form));
    CHECK(!form_action_valid(FormAction::DoorName, form));
    CHECK(parse_form("token=abcdef&confirm=ROTATE&name=Garage", form));
    CHECK(!form_action_valid(FormAction::Rotate, form));
    CHECK(parse_form("token=abcdef&confirm=NAME&name=Garage&server=198.51.100.5", form));
    CHECK(!form_action_valid(FormAction::DoorName, form));
}

void test_forms() {
    Form form{};
    CHECK(
        parse_form("ssid=Garage+WiFi&password=secret%2Bpass%3D&token=abc%31&confirm=UNPAIR", form));
    CHECK(std::string_view(form.ssid) == "Garage WiFi");
    CHECK(std::string_view(form.password) == "secret+pass=");
    CHECK(std::string_view(form.token) == "abc1");
    CHECK(std::string_view(form.confirm) == "UNPAIR");
    CHECK(form.present == 15);
    for (const auto field : {Field::Ssid, Field::Password, Field::Token, Field::Confirm})
        CHECK(form.has(field));

    CHECK(parse_form("token=abcdef&confirm=ROTATE", form));
    CHECK(form.has(Field::Token) && form.has(Field::Confirm));
    CHECK(!form.has(Field::Ssid) && !form.has(Field::Password));
    CHECK(form.ssid[0] == '\0' && form.password[0] == '\0');
    CHECK(parse_form("ssid=+Garage+&password=&token=x", form));
    CHECK(std::string_view(form.ssid) == " Garage ");
    CHECK(form.has(Field::Password) && form.password[0] == '\0');
    CHECK(!form.has(Field::Confirm));
    CHECK(parse_form("%73sid=%c3%a4%26%3d%2B&password=literal=equals", form));
    CHECK(std::string_view(form.ssid) == "ä&=+");
    CHECK(std::string_view(form.password) == "literal=equals");
    CHECK(parse_form("token=%2531", form));
    CHECK(std::string_view(form.token) == "%31"); // exactly one decoding pass
    CHECK(parse_form("token=", form));            // presence and emptiness remain distinct
    CHECK(form.has(Field::Token) && form.token[0] == '\0');

    const std::string exact = "ssid=" + std::string(32, 's') + "&password=" + std::string(64, 'a') +
                              "&token=" + std::string(32, 't') + "&confirm=" + std::string(7, 'c');
    CHECK(parse_form(exact, form));
    CHECK(std::strlen(form.ssid) == 32 && std::strlen(form.password) == 64 &&
          std::strlen(form.token) == 32 && std::strlen(form.confirm) == 7);

    Form before{};
    std::strcpy(before.ssid, "keep ssid");
    std::strcpy(before.password, "keep password");
    std::strcpy(before.token, "keep token");
    std::strcpy(before.confirm, "keep");
    before.present = 15;
    for (const std::string_view malformed : {"",
                                             "ssid",
                                             "=value",
                                             "&ssid=x",
                                             "ssid=x&",
                                             "ssid=x&&password=y",
                                             "unknown=x",
                                             "old_ssid=x",
                                             "ssid=x&unknown=y",
                                             "ssid=x&ssid=y",
                                             "ssid=x&%73sid=y",
                                             "token=a&token=b",
                                             "confirm=U&confirm=R",
                                             "password=x&password=y",
                                             "SSID=x",
                                             "ssid=%",
                                             "ssid=%1",
                                             "ssid=%GG",
                                             "ssid=%0g",
                                             "ssid=%g0",
                                             "ssid=%00",
                                             "ss%00id=x",
                                             "ssid=x%00y",
                                             "ssid=A&password=B&token=C&confirm=%",
                                             "passwor%64%00=x",
                                             "really_long_unknown_key=x"}) {
        form = before;
        CHECK(!parse_form(malformed, form));
        CHECK(same_form(form, before));
    }
    const std::array<std::string, 6> overflow = {
        "ssid=" + std::string(33, 's'),   "password=" + std::string(65, 'p'),
        "token=" + std::string(33, 't'),  "confirm=" + std::string(8, 'c'),
        "token=" + std::string(506, 'x'), "token=" + std::string(507, 'x')};
    CHECK(overflow[4].size() == FORM_BODY_MAX);
    CHECK(overflow[5].size() == FORM_BODY_MAX + 1);
    for (const auto& malformed : overflow) {
        form = before;
        CHECK(!parse_form(malformed, form));
        CHECK(same_form(form, before));
    }
    constexpr char raw_nul[] = {'s', 's', 'i', 'd', '=', 'a', '\0', 'b'};
    form                     = before;
    CHECK(!parse_form(std::string_view(raw_nul, sizeof(raw_nul)), form));
    CHECK(same_form(form, before));

    // A caller-owned destination may also contain the body. Staging still makes
    // publication atomic and prevents output writes from corrupting unread input.
    std::strcpy(form.ssid, "ssid=Garage&password=");
    CHECK(parse_form(std::string_view(form.ssid), form));
    CHECK(std::string_view(form.ssid) == "Garage" && form.has(Field::Password));
}

void test_motion_forms() {
    MotionForm form{};
    CHECK(parse_motion_form("command=position&position=33&token=" + std::string(32, 'a'), form));
    CHECK(form.has(MotionField::Command) && std::string_view(form.command) == "position");
    CHECK(form.has(MotionField::Position) && std::string_view(form.position) == "33");
    CHECK(form.has(MotionField::Token) && std::string_view(form.token) == std::string(32, 'a'));

    CHECK(parse_motion_form("command=position&position=%35%30", form));
    CHECK(std::string_view(form.position) == "50");
    CHECK(parse_motion_form("command=open", form));
    CHECK(form.has(MotionField::Command) && !form.has(MotionField::Position) &&
          !form.has(MotionField::Token));
    CHECK(parse_motion_form("command=light_on&token=abc", form));
    CHECK(std::string_view(form.command) == "light_on");

    MotionForm before{};
    std::strcpy(before.command, "keep");
    std::strcpy(before.position, "42");
    before.present = static_cast<uint8_t>(MotionField::Command);
    for (const std::string_view malformed :
         {"", "command", "command=position&", "command=open&extra=1", "command=open&command=close",
          "position=50&position=12345678", "position=50&position=51", "token=a&token=b",
          "command=%GG", "position=50&%70osition=60", "command=position&position=12345678"}) {
        form = before;
        CHECK(!parse_motion_form(malformed, form));
        CHECK(std::strcmp(form.command, before.command) == 0 &&
              std::strcmp(form.position, before.position) == 0 && form.present == before.present);
    }
    const std::string over_token = "token=" + std::string(33, 'x');
    form                         = before;
    CHECK(!parse_motion_form(over_token, form));
    CHECK(std::strcmp(form.command, before.command) == 0 &&
          std::strcmp(form.position, before.position) == 0 && form.present == before.present);

    uint8_t pct = 99;
    CHECK(parse_position_percent("0", pct) && pct == 0);
    CHECK(parse_position_percent("33", pct) && pct == 33);
    CHECK(parse_position_percent("100", pct) && pct == 100);
    for (const std::string_view bad : {"", "00", "05", "033", "101", "-1", "33%", "abc", "999"}) {
        pct = 77;
        CHECK(!parse_position_percent(bad, pct));
        CHECK(pct == 77);
    }
}

void test_http_body_reads() {
    // Exercise the imported production helper through its actual receive seam.
    // The portal's 512-byte limit requires 513 bytes of caller storage for NUL.
    {
        std::array<char, FORM_BODY_MAX> source{};
        for (std::size_t i = 0; i < source.size(); ++i) source[i] = static_cast<char>('a' + i % 26);
        std::array<char, FORM_BODY_MAX + 3> guarded{};
        guarded.fill('!');
        unsigned   calls              = 0;
        const auto allocations_before = allocations;
        const int  result             = http_body_read(
            guarded.data() + 1, FORM_BODY_MAX + 1, source.size(),
            [&](char* destination, std::size_t wanted) -> BodyChunk {
                ++calls;
                CHECK(wanted == source.size());
                std::memcpy(destination, source.data(), wanted);
                return {BodyRecv::Data, wanted};
            },
            []() { return false; });
        CHECK(allocations == allocations_before);
        CHECK(result == static_cast<int>(FORM_BODY_MAX) && calls == 1);
        CHECK(std::memcmp(guarded.data() + 1, source.data(), source.size()) == 0);
        CHECK(guarded[FORM_BODY_MAX + 1] == '\0');
        CHECK(guarded.front() == '!' && guarded.back() == '!');
    }

    // Oversized/empty announcements and missing terminator capacity are refused
    // BEFORE calling recv, rather than partially receiving/truncating a password.
    {
        std::array<char, FORM_BODY_MAX + 1> buffer{};
        buffer.fill('!');
        const auto before = buffer;
        unsigned   calls  = 0;
        const auto recv   = [&](char*, std::size_t) -> BodyChunk {
            ++calls;
            return {BodyRecv::Error, 0};
        };
        CHECK(http_body_read(buffer.data(), buffer.size(), FORM_BODY_MAX + 1, recv) == -1);
        CHECK(http_body_read(buffer.data(), FORM_BODY_MAX, FORM_BODY_MAX, recv) == -1);
        CHECK(http_body_read(buffer.data(), buffer.size(), static_cast<std::size_t>(-1), recv) ==
              -1);
        CHECK(http_body_read(buffer.data(), buffer.size(), 0, recv) == -1);
        CHECK(http_body_read(buffer.data(), 0, 1, recv) == -1);
        CHECK(http_body_read(nullptr, buffer.size(), 1, recv) == -1);
        CHECK(calls == 0 && buffer == before);
    }

    // TCP fragments and recoverable timeout events must form exactly one body.
    // Two timeouts separated by real progress are not consecutive idle failures.
    {
        constexpr std::string_view         body   = "abcdef";
        constexpr std::array<BodyChunk, 6> script = {{{BodyRecv::Data, 2},
                                                      {BodyRecv::Timeout, 0},
                                                      {BodyRecv::Data, 1},
                                                      {BodyRecv::Timeout, 0},
                                                      {BodyRecv::Timeout, 0},
                                                      {BodyRecv::Data, 3}}};
        std::array<char, 8>                buffer{};
        buffer.fill('!');
        std::size_t sent   = 0;
        std::size_t calls  = 0;
        const int   result = http_body_read(
            buffer.data(), buffer.size(), body.size(),
            [&](char* destination, std::size_t wanted) -> BodyChunk {
                CHECK(wanted == body.size() - sent);
                if (calls >= script.size()) return {BodyRecv::Error, 0};
                const auto chunk = script[calls++];
                if (chunk.kind == BodyRecv::Data) {
                    CHECK(chunk.bytes <= wanted);
                    std::memcpy(destination, body.data() + sent, chunk.bytes);
                    sent += chunk.bytes;
                }
                return chunk;
            },
            []() { return false; });
        CHECK(result == 6 && sent == 6 && calls == script.size());
        CHECK(std::string_view(buffer.data()) == body);
        CHECK(buffer[6] == '\0' && buffer[7] == '!');
    }

    // Closing/error, zero-byte progress, and an impossible receive count never
    // turn an incomplete body into a successful input or add a success terminator.
    for (const auto failure : {BodyChunk{BodyRecv::Error, 0}, BodyChunk{BodyRecv::Data, 0},
                               BodyChunk{BodyRecv::Data, 99}}) {
        std::array<char, 6> buffer{};
        buffer.fill('!');
        unsigned  calls  = 0;
        const int result = http_body_read(
            buffer.data(), buffer.size(), 4,
            [&](char* destination, std::size_t wanted) -> BodyChunk {
                ++calls;
                if (calls == 1) {
                    CHECK(wanted == 4);
                    destination[0] = 'a';
                    return {BodyRecv::Data, 1};
                }
                CHECK(wanted == 3);
                return failure;
            },
            []() { return false; });
        CHECK(result == -1 && calls == 2);
        CHECK(buffer[0] == 'a' && buffer[1] == '!' && buffer[4] == '!');
    }

    // A deadline already expired prevents the first receive altogether.
    {
        char     buffer[5] = {'!', '!', '!', '!', '!'};
        unsigned calls     = 0;
        CHECK(http_body_read(
                  buffer, sizeof(buffer), 4,
                  [&](char*, std::size_t) -> BodyChunk {
                      ++calls;
                      return {BodyRecv::Data, 4};
                  },
                  []() { return true; }) == -1);
        CHECK(calls == 0 && buffer[0] == '!');
    }

    // The deadline is checked again before every subsequent receive. One byte
    // of prior progress cannot authorize another recv after the total budget.
    {
        char      buffer[5]       = {'!', '!', '!', '!', '!'};
        unsigned  calls           = 0;
        unsigned  deadline_checks = 0;
        const int result          = http_body_read(
            buffer, sizeof(buffer), 4,
            [&](char* destination, std::size_t) -> BodyChunk {
                ++calls;
                destination[0] = 'a';
                return {BodyRecv::Data, 1};
            },
            [&]() { return ++deadline_checks >= 3; });
        CHECK(result == -1 && calls == 1 && deadline_checks == 3);
        CHECK(buffer[0] == 'a' && buffer[1] == '!');
    }

    // Even the final fragment that fills the advertised body must lose if the
    // absolute deadline expires DURING recv. It must never return partial/full
    // success merely because that last receive reports enough bytes.
    for (const std::size_t fragment : {std::size_t{1}, std::size_t{4}}) {
        char      buffer[5] = {'!', '!', '!', '!', '!'};
        uint64_t  now       = 0;
        unsigned  calls     = 0;
        const int result    = http_body_read(
            buffer, sizeof(buffer), 4,
            [&](char* destination, std::size_t) -> BodyChunk {
                ++calls;
                std::memset(destination, 'a', fragment);
                now = 10;
                return {BodyRecv::Data, fragment};
            },
            [&]() { return now >= 10; });
        CHECK(result == -1 && calls == 1);
        CHECK(buffer[4] == '!');
    }

    // Permanent silence is bounded independently of a progressing clock.
    {
        char      buffer[5] = {'!', '!', '!', '!', '!'};
        unsigned  calls     = 0;
        const int result    = http_body_read(
            buffer, sizeof(buffer), 4,
            [&](char*, std::size_t) -> BodyChunk {
                ++calls;
                return {BodyRecv::Timeout, 0};
            },
            []() { return false; });
        CHECK(result == -1 && calls == BODY_MAX_IDLE + 1);
        CHECK(BODY_MAX_IDLE >= 1 && BODY_MAX_IDLE <= 4);
        CHECK(buffer[0] == '!' && buffer[4] == '!');
    }

    // Tiny progress resets only consecutive idleness, never cumulative idleness.
    {
        std::array<char, 13> buffer{};
        unsigned             calls  = 0;
        unsigned             bytes  = 0;
        const int            result = http_body_read(
            buffer.data(), buffer.size(), 12,
            [&](char* destination, std::size_t) -> BodyChunk {
                if (++calls % 3 != 0) return {BodyRecv::Timeout, 0};
                destination[0] = 'a';
                ++bytes;
                return {BodyRecv::Data, 1};
            },
            []() { return false; });
        CHECK(result == -1 && calls == 31 && bytes == 10);
    }
}

void test_bounded_parser_corpus() {
    uint32_t random = 0xA131094U;
    auto     next   = [&random]() {
        random ^= random << 13U;
        random ^= random >> 17U;
        random ^= random << 5U;
        return random;
    };
    std::array<char, FORM_BODY_MAX + 1> bytes{};
    for (unsigned iteration = 0; iteration < 10000; ++iteration) {
        const std::size_t size = next() % bytes.size();
        for (auto& byte : bytes) byte = static_cast<char>(next());
        if (iteration % 2 == 0 && size >= 6) std::memcpy(bytes.data(), "token=", 6);
        struct GuardedForm {
            uint64_t guard_before = 0x1122334455667788ULL;
            Form     form{};
            uint64_t guard_after = 0x8877665544332211ULL;
        } guarded;
        std::strcpy(guarded.form.ssid, "keep");
        const Form before             = guarded.form;
        const auto allocations_before = allocations;
        const bool valid = parse_form(std::string_view(bytes.data(), size), guarded.form);
        CHECK(allocations_before == allocations);
        CHECK(guarded.guard_before == 0x1122334455667788ULL);
        CHECK(guarded.guard_after == 0x8877665544332211ULL);
        if (!valid)
            CHECK(same_form(before, guarded.form));
        else {
            CHECK(guarded.form.present != 0 && guarded.form.present <= 127);
            CHECK(guarded.form.ssid[32] == '\0' && guarded.form.password[64] == '\0' &&
                  guarded.form.token[32] == '\0' && guarded.form.confirm[7] == '\0');
        }
    }
}

void test_form_content_type() {
    CHECK(form_content_type("application/x-www-form-urlencoded"));
    CHECK(form_content_type("  application/x-www-form-urlencoded; charset=utf-8"));
    CHECK(form_content_type("Application/X-WWW-Form-Urlencoded ; charset=UTF-8"));
    CHECK(!form_content_type("application/x-www-form-urlencoded-extra"));
    CHECK(!form_content_type("application/json"));
    CHECK(!form_content_type(""));
}

void test_syslog_tcp_probe_policy() {
    using namespace supramatic::syslog;
    static_assert(kSyslogTcpProbeTimeoutMs == 800);
    static_assert(kSyslogTcpProbeHoldMs == 60000);
    static_assert(kSyslogTcpProbeRetryMs == 10000);
    static_assert(kSyslogSaveDnsTimeoutMs == 2000);
    static_assert(!syslog_tcp_probe_port_valid(0));
    static_assert(syslog_tcp_probe_port_valid(1));
    static_assert(syslog_tcp_probe_port_valid(514));
    static_assert(syslog_tcp_probe_port_valid(65535));
    static_assert(syslog_probe_reason_from_errno(0) == ProbeReason::Ok);
    static_assert(syslog_probe_reason_from_errno(EISCONN) == ProbeReason::Ok);
    static_assert(syslog_probe_reason_from_errno(ECONNREFUSED) == ProbeReason::Refused);
    static_assert(syslog_probe_reason_from_errno(ETIMEDOUT) == ProbeReason::Timeout);
    static_assert(syslog_probe_reason_from_errno(EHOSTUNREACH) == ProbeReason::Unreachable);
    static_assert(syslog_save_probe_http_status(ProbeReason::Ok) == 200);
    static_assert(syslog_save_probe_http_status(ProbeReason::NoWifi) == 503);
    static_assert(syslog_save_probe_http_status(ProbeReason::Dns) == 502);
    static_assert(syslog_save_probe_http_status(ProbeReason::Refused) == 502);
    static_assert(syslog_save_probe_http_status(ProbeReason::Unreachable) == 502);
    static_assert(syslog_save_probe_http_status(ProbeReason::Timeout) == 504);
    CHECK(!syslog_tcp_probe_port_valid(0));
    CHECK(syslog_tcp_probe_port_valid(514));
    CHECK(syslog_tcp_probe_connected(0));
    CHECK(syslog_tcp_probe_connected(EISCONN));
    CHECK(!syslog_tcp_probe_connected(ECONNREFUSED));
    CHECK(!syslog_tcp_probe_connected(ETIMEDOUT));
    CHECK(!syslog_tcp_probe_connected(EHOSTUNREACH));
    CHECK(!syslog_tcp_probe_connected(EINPROGRESS));
    CHECK(!syslog_tcp_probe_hold_active(false, 1000, 1000));
    CHECK(!syslog_tcp_probe_hold_active(true, 2000, 1999));
    CHECK(syslog_tcp_probe_hold_active(true, 1000, 1000));
    CHECK(syslog_tcp_probe_hold_active(true, 1000, 60999));
    CHECK(!syslog_tcp_probe_hold_active(true, 1000, 61000));
    CHECK(std::strcmp(syslog_probe_reason_name(ProbeReason::None), "none") == 0);
    CHECK(std::strcmp(syslog_probe_reason_name(ProbeReason::Pending), "pending") == 0);
    CHECK(std::strcmp(syslog_probe_reason_name(ProbeReason::Ok), "ok") == 0);
    CHECK(std::strcmp(syslog_probe_reason_name(ProbeReason::NoWifi), "no_wifi") == 0);
    CHECK(std::strcmp(syslog_probe_reason_name(ProbeReason::Dns), "dns") == 0);
    CHECK(std::strcmp(syslog_probe_reason_name(ProbeReason::Refused), "refused") == 0);
    CHECK(std::strcmp(syslog_probe_reason_name(ProbeReason::Timeout), "timeout") == 0);
    CHECK(std::strcmp(syslog_probe_reason_name(ProbeReason::Unreachable), "unreachable") == 0);
    CHECK(std::strcmp(syslog_save_probe_http_message(ProbeReason::NoWifi),
                      "Wi-Fi is not connected") == 0);
    CHECK(std::strcmp(syslog_save_probe_http_message(ProbeReason::Dns),
                      "Syslog DNS lookup failed") == 0);
    CHECK(std::strcmp(syslog_save_probe_http_message(ProbeReason::Refused),
                      "Syslog connection refused") == 0);
    CHECK(std::strcmp(syslog_save_probe_http_message(ProbeReason::Timeout),
                      "Syslog connection timed out") == 0);
    CHECK(std::strcmp(syslog_save_probe_http_message(ProbeReason::Unreachable),
                      "Syslog target unreachable") == 0);
}
} // namespace

int main() {
    static_assert(noexcept(parse_form({}, *static_cast<Form*>(nullptr))), "pure noexcept parser");
    static_assert(noexcept(parse_motion_form({}, *static_cast<MotionForm*>(nullptr))),
                  "pure noexcept motion parser");
    static_assert(noexcept(parse_position_percent({}, *static_cast<uint8_t*>(nullptr))),
                  "pure noexcept position parser");
    test_credentials();
    test_rollback();
    test_setup_authorization();
    test_setup_button();
    test_status_led();
    test_pairing_codes();
    test_form_actions();
    test_door_name();
    test_forms();
    test_motion_forms();
    test_http_body_reads();
    test_bounded_parser_corpus();
    test_form_content_type();
    test_syslog_tcp_probe_policy();
    std::printf("provisioning logic: %u checks, %u failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
