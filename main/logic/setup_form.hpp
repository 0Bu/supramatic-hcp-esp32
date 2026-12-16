#pragma once
// URL percent-decoding adapted from tesla-key-esp32/main/provisioning.cpp,
// commit 930b6967b296dab8a08c72890eb4e9662344621a (same author; see docs/REUSE.md).
// Its allocating substring search is replaced with a bounded, whole-form parser:
// exact field names, rejection of duplicates and unknown fields, and atomic publication.
#include "door_card_name.hpp"
#include "syslog_policy.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

namespace supramatic::setup {

inline constexpr std::size_t FORM_BODY_MAX = 512;

enum class Field : uint8_t {
    Ssid     = 1,
    Password = 2,
    Token    = 4,
    Confirm  = 8,
    Server   = 16,
    Port     = 32,
    Name     = 64
};

struct Form {
    char         ssid[33]{};
    char         password[65]{};
    char         token[33]{};
    char         confirm[8]{};
    char         server[syslog::SERVER_BUFFER_SIZE]{}, port[6]{};
    DoorCardName name{};
    uint8_t      present = 0;

    bool has(Field field) const noexcept {
        const auto bit = static_cast<uint8_t>(field);
        return (present & bit) == bit;
    }
};

static_assert(std::is_trivially_copyable<Form>::value, "form output must own no heap storage");

// The management actions of the home-network UI. Each one carries its own typed
// confirmation word and rejects fields that belong to another action.
enum class FormAction : uint8_t { Rotate, Unpair, Syslog, MatterUnpair, MatterOpen, DoorName };
inline const char* form_confirmation(FormAction action) noexcept {
    switch (action) {
    case FormAction::Syslog:
        return "SYSLOG";
    case FormAction::Unpair:
        return "UNPAIR";
    case FormAction::MatterUnpair:
        return "MUNPAIR";
    case FormAction::MatterOpen:
        return "MOPEN";
    case FormAction::DoorName:
        return "NAME";
    case FormAction::Rotate:
        break;
    }
    return "ROTATE";
}
inline bool form_action_valid(FormAction action, const Form& form) noexcept {
    if (!form.has(Field::Confirm) || std::strcmp(form.confirm, form_confirmation(action)) != 0)
        return false;
    if (form.has(Field::Ssid) || form.has(Field::Password)) return false;
    if (form.has(Field::Name) != (action == FormAction::DoorName)) return false;
    if (action == FormAction::Syslog) return form.has(Field::Server);
    return !form.has(Field::Server) && !form.has(Field::Port);
}

namespace detail {
inline int form_hex(char character) noexcept {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    return -1;
}

inline bool decode_form_component(std::string_view encoded, char* out,
                                  std::size_t capacity) noexcept {
    if (out == nullptr || capacity == 0) return false;
    std::size_t written = 0;
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        char character = encoded[i];
        if (character == '+') {
            character = ' ';
        } else if (character == '%') {
            if (encoded.size() - i < 3) return false;
            const int high = form_hex(encoded[i + 1]);
            const int low  = form_hex(encoded[i + 2]);
            if (high < 0 || low < 0) return false;
            character = static_cast<char>(high * 16 + low);
            i += 2;
        }
        if (character == '\0' || written >= capacity - 1) return false;
        out[written++] = character;
    }
    out[written] = '\0';
    return true;
}
} // namespace detail

// Parse application/x-www-form-urlencoded bytes after complete HTTP body
// reassembly. Allows subsets for different routes, but at least one exact field.
// The route MUST check required field presence and validate credentials, token
// equality and confirmation separately. An empty password is a supplied value.
// Output is unchanged on any failure. The card name alone is trimmed and validated.
inline bool parse_form(std::string_view body, Form& out) noexcept {
    if (body.empty() || body.size() > FORM_BODY_MAX) return false;
    Form staged{};
    for (;;) {
        const auto delimiter = body.find('&');
        const auto item      = body.substr(0, delimiter);
        const auto equals    = item.find('=');
        if (item.empty() || equals == std::string_view::npos || equals == 0) return false;
        char key[9]{}; // longest allowed key is "password"
        if (!detail::decode_form_component(item.substr(0, equals), key, sizeof(key))) return false;

        Field                  field{};
        char*                  destination = nullptr;
        std::size_t            capacity    = 0;
        const std::string_view decoded_key(key);
        if (decoded_key == "ssid") {
            field       = Field::Ssid;
            destination = staged.ssid;
            capacity    = sizeof(staged.ssid);
        } else if (decoded_key == "password") {
            field       = Field::Password;
            destination = staged.password;
            capacity    = sizeof(staged.password);
        } else if (decoded_key == "token") {
            field       = Field::Token;
            destination = staged.token;
            capacity    = sizeof(staged.token);
        } else if (decoded_key == "confirm") {
            field       = Field::Confirm;
            destination = staged.confirm;
            capacity    = sizeof(staged.confirm);
        } else if (decoded_key == "server") {
            field       = Field::Server;
            destination = staged.server;
            capacity    = sizeof(staged.server);
        } else if (decoded_key == "port") {
            field       = Field::Port;
            destination = staged.port;
            capacity    = sizeof(staged.port);
        } else if (decoded_key == "name") {
            field = Field::Name;
        } else {
            return false;
        }
        if (staged.has(field)) return false;
        const auto encoded = item.substr(equals + 1);
        if (field == Field::Name) {
            char decoded[FORM_BODY_MAX + 1];
            if (!detail::decode_form_component(encoded, decoded, sizeof(decoded)) ||
                !normalize_door_name(decoded, staged.name))
                return false;
        } else if (!detail::decode_form_component(encoded, destination, capacity)) {
            return false;
        }
        staged.present = static_cast<uint8_t>(staged.present | static_cast<uint8_t>(field));
        if (delimiter == std::string_view::npos) break;
        body.remove_prefix(delimiter + 1);
        if (body.empty()) return false; // reject a trailing empty field
    }
    out = staged;
    return true;
}

enum class MotionField : uint8_t { Token = 1, Command = 2, Position = 4 };

struct MotionForm {
    char    token[33]{};
    char    command[16]{};
    char    position[8]{};
    uint8_t present = 0;

    bool has(MotionField field) const noexcept {
        const auto bit = static_cast<uint8_t>(field);
        return (present & bit) == bit;
    }
};

static_assert(std::is_trivially_copyable<MotionForm>::value,
              "motion form output must own no heap storage");

inline bool parse_motion_form(std::string_view body, MotionForm& out) noexcept {
    if (body.empty() || body.size() > FORM_BODY_MAX) return false;
    MotionForm staged{};
    for (;;) {
        const auto delimiter = body.find('&');
        const auto item      = body.substr(0, delimiter);
        const auto equals    = item.find('=');
        if (item.empty() || equals == std::string_view::npos || equals == 0) return false;
        char key[9]{}; // longest allowed key is "position"
        if (!detail::decode_form_component(item.substr(0, equals), key, sizeof(key))) return false;

        MotionField            field{};
        char*                  destination = nullptr;
        std::size_t            capacity    = 0;
        const std::string_view decoded_key(key);
        if (decoded_key == "token") {
            field       = MotionField::Token;
            destination = staged.token;
            capacity    = sizeof(staged.token);
        } else if (decoded_key == "command") {
            field       = MotionField::Command;
            destination = staged.command;
            capacity    = sizeof(staged.command);
        } else if (decoded_key == "position") {
            field       = MotionField::Position;
            destination = staged.position;
            capacity    = sizeof(staged.position);
        } else {
            return false;
        }
        if (staged.has(field)) return false;
        const auto encoded = item.substr(equals + 1);
        if (!detail::decode_form_component(encoded, destination, capacity)) return false;
        staged.present = static_cast<uint8_t>(staged.present | static_cast<uint8_t>(field));
        if (delimiter == std::string_view::npos) break;
        body.remove_prefix(delimiter + 1);
        if (body.empty()) return false;
    }
    out = staged;
    return true;
}

inline bool form_content_type(std::string_view value) noexcept {
    constexpr std::string_view expected = "application/x-www-form-urlencoded";
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
    if (value.size() < expected.size()) return false;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        char c = value[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        if (c != expected[i]) return false;
    }
    value.remove_prefix(expected.size());
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.remove_prefix(1);
    return value.empty() || value.front() == ';';
}

inline bool parse_position_percent(std::string_view value, uint8_t& out_pct) noexcept {
    if (value.empty() || value.size() > 3) return false;
    if (value.size() > 1 && value[0] == '0') return false;
    unsigned pct = 0;
    for (const char ch : value) {
        if (ch < '0' || ch > '9') return false;
        pct = pct * 10U + static_cast<unsigned>(ch - '0');
    }
    if (pct > 100U) return false;
    out_pct = static_cast<uint8_t>(pct);
    return true;
}

} // namespace supramatic::setup
