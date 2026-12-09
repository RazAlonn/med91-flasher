#include "measuring.hpp"

#include "catalog.hpp"
#include "protocol.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>

namespace med9::diag {

namespace {

constexpr std::size_t kMaxDisplayedFields = 4U;

struct TypeLabelUnit {
    std::string_view label;
    std::string_view unit;
};

// Default label + unit per measuring type byte 0x00..0xA7 (verbatim from reference meas_labels.rs).
// Units preserve the exact leading-space convention (" mbar", " /min", but "°C" without leading space).
constexpr std::array<TypeLabelUnit, 0xA8U> kTypeLabelUnit = {{
    {" ", ""},                                    // 0x00
    {"RPM", " /min"},                             // 0x01
    {"Load", " %"},                               // 0x02
    {"T.B. Angle", "°"},                          // 0x03
    {"Ign. Timing", "°"},                         // 0x04
    {"Temperature", "°C"},                        // 0x05
    {"Voltage", " V"},                            // 0x06
    {"Speed", " km/h"},                           // 0x07
    {"(no units)", ""},                           // 0x08
    {"Steering Angle", "°"},                      // 0x09
    {"Warm or Cold", ""},                         // 0x0a
    {"Lambda Factor", ""},                        // 0x0b
    {"Ohms", ""},                                 // 0x0c
    {"Distance", " mm"},                          // 0x0d
    {"Absolute Pres.", " bar"},                   // 0x0e
    {"Inj. On Time", " ms"},                      // 0x0f
    {"Bin. Bits", ""},                            // 0x10
    {" ", ""},                                    // 0x11
    {"Absolute Pres.", " mbar"},                  // 0x12
    {"Tank Cont.", " l"},                         // 0x13
    {"Lambda", " %"},                             // 0x14
    {"Voltage", " V"},                            // 0x15
    {"Time", " ms"},                              // 0x16
    {"Duty Cycle", " %"},                         // 0x17
    {"Current", " A"},                            // 0x18
    {"Mass Flow", " g/s"},                        // 0x19
    {"Temperature", "°C"},                        // 0x1a
    {"Ign. Timing", "°"},                         // 0x1b
    {"(no units)", ""},                           // 0x1c
    {"Map Number", ""},                           // 0x1d
    {"Knock Reg.", "°"},                          // 0x1e
    {"(no units)", ""},                           // 0x1f
    {"(no units)", ""},                           // 0x20
    {"Load", " %"},                               // 0x21
    {"Idle Stabilization", "°KW"},                // 0x22
    {"Fuel Consump.", " l/h"},                    // 0x23
    {"Mileage", " km"},                           // 0x24
    {" ", ""},                                    // 0x25
    {"Segment Corr.", "°KW"},                     // 0x26
    {"Inj. Quantity", ""},                        // 0x27
    {"Drive Current", " A"},                      // 0x28
    {"Charge", " Ah"},                            // 0x29
    {"Power", " kW"},                             // 0x2a
    {"Battery Volts", " V"},                      // 0x2b
    {"Clock", " h"},                              // 0x2c
    {"Fuel Consump.", " l/100km"},                // 0x2d
    {"Segment Corr.", "°KW"},                     // 0x2e
    {"Time Corr.", " ms"},                        // 0x2f
    {"(no units)", ""},                           // 0x30
    {"Mass Air / Rev.", ""},                      // 0x31
    {"Pressure", " mbar"},                        // 0x32
    {"Inj. Quantity", ""},                        // 0x33
    {"Torque", " Nm"},                            // 0x34
    {"Mass Flow", " g/s"},                        // 0x35
    {"Count", ""},                                // 0x36
    {"Time", " s"},                               // 0x37
    {"Work Shop Code", ""},                       // 0x38
    {"Work Shop Code", ""},                       // 0x39
    {"Misfires", " /s"},                          // 0x3a
    {"(no units)", ""},                           // 0x3b
    {"Time", " s"},                               // 0x3c
    {"Difference", ""},                           // 0x3d
    {"Time", " s"},                               // 0x3e
    {" ", ""},                                    // 0x3f
    {"Resistance", " ohms"},                      // 0x40
    {"Distance", " mm"},                          // 0x41
    {"Voltage", " V"},                            // 0x42
    {"Steering Angle", "°"},                      // 0x43
    {"Turn Rate", "°/s"},                         // 0x44
    {"Pressure", " bar"},                         // 0x45
    {"Lateral Accel.", " m/s*2"},                 // 0x46
    {"Distance", " cm"},                          // 0x47
    {"Voltage", " V"},                            // 0x48
    {"Resistance", " ohms"},                      // 0x49
    {"Time (Months)", ""},                        // 0x4a
    {"Error Code", ""},                           // 0x4b
    {"Resistance", " kOhm"},                      // 0x4c
    {"Voltage", " V"},                            // 0x4d
    {"Misfires", "/s"},                           // 0x4e
    {"Chan. Number", ""},                         // 0x4f
    {"Resistance", " kOhm"},                      // 0x50
    {"Steering Angle", "°"},                      // 0x51
    {"Lateral Accel.", " m/s^2"},                 // 0x52
    {"Pressure", " bar"},                         // 0x53
    {"Acceleration", " m/s^2"},                   // 0x54
    {"Turn Rate", "°/s"},                         // 0x55
    {"Current", " A"},                            // 0x56
    {"Turn Rate", "°/s"},                         // 0x57
    {"Resistance", " kOhm"},                      // 0x58
    {"ON Time", " h"},                            // 0x59
    {"Mass/Weight", " kg"},                       // 0x5a
    {"Steering Angle", "°"},                      // 0x5b
    {"Mileage", " km"},                           // 0x5c
    {"Torque", " Nm"},                            // 0x5d
    {"Torque", " Nm"},                            // 0x5e
    {" ", ""},                                    // 0x5f
    {"Pressure", " mbar"},                        // 0x60
    {"CAT Temp.", "°C"},                          // 0x61
    {"Impulses", " /km"},                         // 0x62
    {"(no units)", ""},                           // 0x63
    {"Pressure", " bar"},                         // 0x64
    {"Steig. Befuellungskennlinie", " l/mm"},     // 0x65
    {"Content", " mm"},                           // 0x66
    {"Voltage", " V"},                            // 0x67
    {"milliliters", " ml"},                       // 0x68
    {"Distance", " m"},                           // 0x69
    {"Speed", " km/h"},                           // 0x6a
    {"Hex Value", ""},                            // 0x6b
    {"Freeze Frame", ""},                         // 0x6c
    {"Gateway Status", ""},                       // 0x6d
    {"Workshop ID", ""},                          // 0x6e
    {"Mileage", " km"},                           // 0x6f
    {"Angle", "°"},                               // 0x70
    {"(no units)", ""},                           // 0x71
    {"Altitude", " m"},                           // 0x72
    {"Output", " W"},                             // 0x73
    {"RPM", " /min"},                             // 0x74
    {"Temperature", "°C"},                        // 0x75
    {" ", ""},                                    // 0x76
    {" ", " %"},                                  // 0x77
    {"Angle", " °"},                              // 0x78
    {" ", ""},                                    // 0x79
    {" ", ""},                                    // 0x7a
    {" ", ""},                                    // 0x7b
    {"Current", " mA"},                           // 0x7c
    {"Attenuation", " dB"},                       // 0x7d
    {" ", ""},                                    // 0x7e
    {"Date", ""},                                 // 0x7f
    {"RPM", " /min"},                             // 0x80
    {"Load", " %"},                               // 0x81
    {"Current", " A"},                            // 0x82
    {"Ign. Timing", "°"},                         // 0x83
    {"T.B. Angle", "°"},                          // 0x84
    {"Voltage", " V"},                            // 0x85
    {"Speed", " km/h"},                           // 0x86
    {"(no units)", ""},                           // 0x87
    {"Bin. Bits", ""},                            // 0x88
    {"Inj. On Time", " ms"},                      // 0x89
    {"Knock Sensor", " V"},                       // 0x8a
    {"RPM", ""},                                  // 0x8b
    {"Temperature", "°C"},                        // 0x8c
    {" ", ""},                                    // 0x8d
    {" ", ""},                                    // 0x8e
    {"Ign. Timing", "°"},                         // 0x8f
    {"Fuel Consump.", " l/h"},                    // 0x90
    {"Fuel Consump.", " l/100"},                  // 0x91
    {"Lambda Factor", ""},                        // 0x92
    {"Inclination", " %"},                        // 0x93
    {"Slip RPM", ""},                             // 0x94
    {"Temperature", "°C"},                        // 0x95
    {"Mass Flow", " g/s"},                        // 0x96
    {"Idle Stabilization", "°KW"},                // 0x97
    {"Mass Air / Rev.", ""},                      // 0x98
    {"Inj. Quantity", ""},                        // 0x99
    {"Angle", "°"},                               // 0x9a
    {"Angle", "°"},                               // 0x9b
    {"Distance", " cm"},                          // 0x9c
    {"Distance", " cm"},                          // 0x9d
    {"Speed", " km/h"},                           // 0x9e
    {"Temperature", "°C"},                        // 0x9f
    {" ", ""},                                    // 0xa0
    {"Bin. Bits", ""},                            // 0xa1
    {"Angle", "°"},                               // 0xa2
    {"Clock", " h"},                              // 0xa3
    {" ", " %"},                                  // 0xa4
    {"Current", " mA"},                           // 0xa5
    {"Turn Rate", "°/s"},                         // 0xa6
    {"Resistance", " mOhm"},                      // 0xa7
}};

[[nodiscard]] constexpr std::uint16_t ab16(std::uint8_t a, std::uint8_t b) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(a) << 8U) | static_cast<std::uint16_t>(b));
}

[[nodiscard]] constexpr std::uint16_t ba16(std::uint8_t a, std::uint8_t b) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b) << 8U) | static_cast<std::uint16_t>(a));
}

[[nodiscard]] constexpr double ab16_sum255(std::uint8_t a, std::uint8_t b) noexcept {
    return static_cast<double>(a) * 255.0 + static_cast<double>(b);
}

// Masked-word signed int16 decode (not IEEE half-float):
// build big-endian word (a<<8)|b, OR `set_mask` if sign bit is set else AND `clr_mask`,
// then sign-extend the 16-bit bit pattern to signed int16.
[[nodiscard]] constexpr double masked_word_s16(
    std::uint8_t a,
    std::uint8_t b,
    std::uint16_t set_mask,
    std::uint16_t clr_mask) noexcept {
    const std::uint16_t raw = ab16(a, b);
    const std::uint16_t masked = ((raw & 0x8000U) != 0U)
        ? static_cast<std::uint16_t>(raw | set_mask)
        : static_cast<std::uint16_t>(raw & clr_mask);
    return static_cast<double>(static_cast<std::int16_t>(masked));
}

[[nodiscard]] std::string bits8(std::uint8_t v) {
    std::string out(8U, '0');
    for (std::size_t bit = 0U; bit < 8U; ++bit) {
        if (((v >> (7U - bit)) & 1U) != 0U) {
            out.at(bit) = '1';
        }
    }
    return out;
}

[[nodiscard]] std::string ascii2(std::uint8_t a, std::uint8_t b) {
    auto printable = [](std::uint8_t x) noexcept -> char {
        return (x >= 0x20U && x < 0x7FU) ? static_cast<char>(x) : '.';
    };
    std::string out;
    out.reserve(2U);
    out.push_back(printable(a));
    out.push_back(printable(b));
    return out;
}

[[nodiscard]] std::string hex_pair_lower(std::uint8_t a, std::uint8_t b) {
    std::array<char, 8> buf{};
    const int n = std::snprintf(buf.data(), buf.size(), "%02x %02x", static_cast<unsigned>(a), static_cast<unsigned>(b));
    return (n > 0) ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string{};
}

[[nodiscard]] std::string format_hex_bytes(std::span<const std::uint8_t> bytes) {
    std::string out;
    out.reserve(bytes.size() * 3U);
    std::array<char, 4> buf{};
    for (std::size_t i = 0U; i < bytes.size(); ++i) {
        if (i > 0U) {
            out.push_back(' ');
        }
        const auto byte_res = proto::read_u8(bytes, i);
        const unsigned val = byte_res.ok() ? static_cast<unsigned>(byte_res.value()) : 0U;
        const int n = std::snprintf(buf.data(), buf.size(), "%02x", val);
        if (n > 0) {
            out.append(buf.data(), static_cast<std::size_t>(n));
        }
    }
    return out;
}

[[nodiscard]] std::string format_status_fallback(const char* prefix, std::uint8_t a, std::uint8_t b) {
    std::array<char, 24> buf{};
    const int n = std::snprintf(
        buf.data(),
        buf.size(),
        "%s %03u %03u",
        prefix,
        static_cast<unsigned>(a),
        static_cast<unsigned>(b));
    return (n > 0) ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string{};
}

[[nodiscard]] MeasuringField make_num(
    std::uint8_t raw_type,
    std::uint8_t a,
    std::uint8_t b,
    double value,
    std::string_view unit) {
    return MeasuringField{raw_type, a, b, value, std::string{unit}, std::nullopt, true};
}

[[nodiscard]] MeasuringField make_txt(
    std::uint8_t raw_type,
    std::uint8_t a,
    std::uint8_t b,
    std::string text) {
    return MeasuringField{
        raw_type,
        a,
        b,
        std::numeric_limits<double>::quiet_NaN(),
        {},
        std::move(text),
        true,
    };
}

[[nodiscard]] MeasuringField make_raw(std::uint8_t raw_type, std::uint8_t a, std::uint8_t b) {
    std::array<char, 48> buf{};
    const int n = std::snprintf(
        buf.data(),
        buf.size(),
        "raw t=%u a=0x%02x b=0x%02x",
        static_cast<unsigned>(raw_type),
        static_cast<unsigned>(a),
        static_cast<unsigned>(b));
    std::string text = (n > 0) ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string{};
    return MeasuringField{
        raw_type,
        a,
        b,
        std::numeric_limits<double>::quiet_NaN(),
        {},
        std::move(text),
        false,
    };
}

[[nodiscard]] std::string_view trim_ascii(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1U);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1U);
    }
    return s;
}

} // namespace

MeasuringField decode_field(std::uint8_t raw_type, std::uint8_t a, std::uint8_t b) {
    const auto af = static_cast<double>(a);
    const auto bf = static_cast<double>(b);
    const auto num = [&](double v, std::string_view u) { return make_num(raw_type, a, b, v, u); };
    const auto txt = [&](std::string s) { return make_txt(raw_type, a, b, std::move(s)); };

    switch (raw_type) {
        case 0x00U:
            return txt("---");
        case 0x01U:
            return num(bf * af * 0.2, "/min");
        case 0x02U:
            return num(bf * af * 0.002, "%");
        case 0x03U:
            return num(bf * af * 0.002, "");
        case 0x04U:
            return num(std::fabs((127.0 - bf) * af * 0.01), "");
        case 0x05U:
            return num((bf - 100.0) * af * 0.1, "");
        case 0x06U:
            return num(bf * af * 0.001, "V");
        case 0x07U:
            return num(bf * af * 0.01, "km/h");
        case 0x08U:
            return num(bf * af * 0.1, "");
        case 0x09U:
            return num((bf - 127.0) * af * 0.02, "");
        case 0x0aU:
            return txt(b < a ? "Cold" : "Warm");
        case 0x0bU:
            return num((bf - 128.0) * af * 0.0001 + 1.0, "");
        case 0x0cU:
            return num(bf * af * 0.001, "");
        case 0x0dU:
            return num((bf - 127.0) * af * 0.001, "mm");
        case 0x0eU:
            return num(bf * af * 0.005, "bar");
        case 0x0fU:
            return num(bf * af * 0.01, "ms");
        case 0x10U:
            return txt(bits8(b));
        case 0x11U:
            return txt(ascii2(a, b));
        case 0x12U:
            return num(bf * af * 0.04, "mbar");
        case 0x13U:
            return num(bf * af * 0.01, "l");
        case 0x14U:
            return num((bf - 128.0) * af * 0.0078125, "%");
        case 0x15U:
            return num(bf * af * 0.001, "V");
        case 0x16U:
            return num(bf * af * 0.001, "ms");
        case 0x17U:
            return num(bf * af * 0.00390625, "%");
        case 0x18U:
            return num(bf * af * 0.001, "A");
        case 0x19U:
            return num(static_cast<double>(ba16(a, b)) * 0.00555555, "g/s");
        case 0x1aU:
            return num(-af + bf, "");
        case 0x1bU:
            return num(std::fabs((bf - 128.0) * af * 0.01), "");
        case 0x1cU:
            return num(-af + bf, "");
        case 0x1dU:
            return txt(b < a ? "Map 1" : "Map 2");
        case 0x1eU:
            return num(bf * af * 0.08333333, "");
        case 0x1fU:
            return num(bf * af * 0.00039063, "");
        case 0x20U:
            return num(static_cast<double>(static_cast<std::int8_t>(b)), "");
        case 0x21U:
            if (a == 0U) {
                return txt("Div.by.Zero!");
            }
            return num((bf / af) * 100.0, "%");
        case 0x22U:
            return num((bf - 128.0) * af * 0.01, "");
        case 0x23U:
            return num(bf * af * 0.01, "l/h");
        case 0x24U:
            return num(static_cast<double>(ab16(a, b)) * 10.0, "km");
        case 0x25U:
            if (ab16(a, b) == 0U) {
                return txt(" ");
            }
            return txt(format_status_fallback("TXT", a, b));
        case 0x26U:
            return num((bf - 128.0) * af * 0.001, "");
        case 0x27U:
            return num(af * bf * 0.003921568627, "");
        case 0x28U:
            return num((ab16_sum255(a, b) - 4000.0) * 0.1, "A");
        case 0x29U:
            return num(af * 255.0 + bf, "Ah");
        case 0x2aU:
            return num((ab16_sum255(a, b) - 4000.0) * 0.1, "kW");
        case 0x2bU:
            return num(ab16_sum255(a, b) * 0.1, "V");
        case 0x2cU: {
            std::array<char, 16> buf{};
            const int n = std::snprintf(
                buf.data(), buf.size(), "%02u:%02u", static_cast<unsigned>(a), static_cast<unsigned>(b));
            return txt((n > 0) ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string{});
        }
        case 0x2dU:
            return num(bf * af * 0.1, "l/100km");
        case 0x2eU:
            return num((static_cast<double>(ab16(a, b)) - 32768.0) * 0.00275, "");
        case 0x2fU:
            return num((bf - 128.0) * af, "ms");
        case 0x30U:
            return num(af * 255.0 + bf, "");
        case 0x31U:
            return num(af * bf * 0.025, "");
        // 0x32: placeholder ("raw id") -> falls through to make_raw.
        case 0x33U:
            return num(((bf - 128.0) * af) / 255.0, "");
        case 0x34U:
            return num((bf - 50.0) * af * 0.02, "Nm");
        case 0x35U:
            return num((static_cast<double>(ba16(a, b)) - 32768.0) * 0.00555555, "g/s");
        case 0x36U:
            return num(static_cast<double>(ab16(a, b)), "");
        case 0x37U:
            return num(bf * af * 0.005, "s");
        case 0x38U:
            return num(static_cast<double>(ab16(a, b)), "");
        case 0x39U:
            return num(static_cast<double>(ab16(a, b)) + 65536.0, "");
        case 0x3aU:
            return num(bf * 1.023, "/s");
        case 0x3bU:
            return num(static_cast<double>(ab16(a, b)) * 3.051757812e-05, "");
        case 0x3cU:
            return num(static_cast<double>(ab16(a, b)) * 0.01, "s");
        // 0x3d: placeholder ("raw id") -> falls through to make_raw.
        case 0x3eU:
            return num(bf * af * 0.256, "s");
        case 0x3fU:
            return txt(hex_pair_lower(a, b));
        case 0x40U:
            return num(af + bf, "ohms");
        case 0x41U:
            return num((bf - 127.0) * af * 0.01, "mm");
        case 0x42U:
            return num(bf * af * 0.00195313, "V");
        case 0x43U:
            return num(masked_word_s16(a, b, 0x7c00U, 0x83ffU) * 2.5, "");
        case 0x44U:
            return num(masked_word_s16(a, b, 0x7c00U, 0x83ffU) * 0.1358, "");
        case 0x45U:
            return num(masked_word_s16(a, b, 0x7c00U, 0x83ffU) * 0.3255, "bar");
        case 0x46U:
            return num(masked_word_s16(a, b, 0x7c00U, 0x83ffU) * 0.192, "m/s²");
        case 0x47U:
            return num(bf * af, "cm");
        case 0x48U:
            return num(((211.0 - af) * bf + 255.0 * af) / 4080.0, "V");
        case 0x49U:
            return num(bf * af * 0.01, "ohms");
        case 0x4aU:
            return num(bf * af * 0.1, "");
        case 0x4bU:
            return num(static_cast<double>(ab16(a, b)), "");
        case 0x4cU:
            return num(af * 255.0 + bf, "kOhm");
        case 0x4dU:
            return num((256.0 * af + 60.0 * bf) / 4080.0, "V");
        case 0x4eU:
            return num(static_cast<double>(static_cast<std::int8_t>(b)) * 1.819, "/s");
        case 0x4fU:
            return num(bf, "");
        case 0x50U:
            return num(static_cast<double>(ab16(a, b)) * 0.01, "kOhm");
        case 0x51U:
            return num(static_cast<double>(static_cast<std::int16_t>(ab16(a, b))) * 0.04375, "");
        case 0x52U:
            return num(static_cast<double>(static_cast<std::int16_t>(ab16(a, b))) * 0.00981, "m/s²");
        case 0x53U:
            return num(static_cast<double>(static_cast<std::int16_t>(ab16(a, b))) * 0.01, "bar");
        case 0x54U:
            return num(masked_word_s16(a, b, 0x7f00U, 0x00ffU) * 0.0973, "m/s²");
        case 0x55U:
            return num(static_cast<double>(static_cast<std::int16_t>(ab16(a, b))) * 0.002865, "");
        case 0x56U:
            return num(bf * af * 0.1, "A");
        case 0x57U:
            return num((bf - 128.0) * af * 0.1, "");
        case 0x58U:
            return num(bf * af * 0.01, "kOhm");
        case 0x59U:
            return num(static_cast<double>(ab16(a, b)), "h");
        case 0x5aU:
            return num(bf * af * 0.1, "kg");
        case 0x5bU:
            return num((bf - 128.0) * af * 0.1, "");
        case 0x5cU:
            return num(bf * af, "km");
        case 0x5dU:
            return num((bf - 128.0) * af * 0.001, "Nm");
        case 0x5eU:
            return num((bf - 128.0) * af * 0.1, "Nm");
        case 0x5fU:
            return txt(hex_pair_lower(a, b));
        case 0x60U:
            return num(bf * af * 0.1, "mbar");
        case 0x61U:
            return num(-af * 5.0 + bf * 5.0, "");
        case 0x62U:
            return num(bf * af * 0.1, "/km");
        case 0x63U:
            return num(static_cast<double>(ab16(a, b)), "");
        case 0x64U:
            return num(af * bf * 0.1, "bar");
        case 0x65U:
            return num(af * bf * 0.001, "l/mm");
        case 0x66U:
            return num(af * bf * 0.1, "mm");
        case 0x67U:
            return num(bf * 0.05 + af, "V");
        case 0x68U:
            return num((bf - 128.0) * af * 0.2, "ml");
        case 0x69U:
            return num((bf - 128.0) * af * 0.01, "m");
        case 0x6aU:
            return num((bf - 128.0) * af * 0.1, "km/h");
        case 0x6bU: {
            std::array<char, 16> buf{};
            const int n = std::snprintf(buf.data(), buf.size(), "0x%04X", static_cast<unsigned>(ab16(a, b)));
            return txt((n > 0) ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string{});
        }
        // 0x6c..0x6f: undefined / 4th-byte types -> fall through to make_raw.
        case 0x70U:
            return num((bf - 128.0) * af * 0.001, "");
        case 0x71U:
            return num((bf - 128.0) * af * 0.01, "");
        case 0x72U:
            return num((bf - 128.0) * af, "m");
        case 0x73U:
            return num(static_cast<double>(ab16(a, b)), "W");
        case 0x74U:
            return num(static_cast<double>(ab16(a, b)), "/min");
        case 0x75U:
            return num((bf - 64.0) * af * 0.01, "");
        case 0x76U:
            return txt(hex_pair_lower(a, b));
        case 0x77U:
            return num(bf * af * 0.01, "%");
        case 0x78U:
            return num(bf * af * 1.411765, "");
        case 0x79U:
            return num(bf * 128.0 + af * 0.5, "");
        case 0x7aU:
            return num((bf - 128.0) * 2.56 + af * 0.01, "");
        case 0x7bU:
            return txt("");
        case 0x7cU:
            return num(af * bf * 0.1, "mA");
        case 0x7dU:
            return num(af - bf, "dB");
        case 0x7eU:
            return num(af * bf * 0.1, "");
        case 0x7fU:
            return txt(std::to_string(static_cast<std::uint32_t>(b & 0x7fU) + 2000U));
        case 0x80U:
            return num(bf * af, "/min");
        case 0x81U:
            return num(bf * af * 0.00390625, "%");
        case 0x82U:
            return num(bf * af * 0.000390625, "A");
        case 0x83U:
            return num(af * bf * 0.5 - 30.0, "");
        case 0x84U:
            return num(bf * af * 0.5, "");
        case 0x85U:
            return num(bf * af * 0.00390625, "V");
        case 0x86U:
            return num(bf * af, "km/h");
        case 0x87U:
            return num(bf * af, "");
        case 0x88U:
            return txt(bits8(b));
        case 0x89U:
            return num(bf * af * 0.01, "ms");
        case 0x8aU:
            return num(bf * af * 0.001, "V");
        case 0x8bU:
        case 0x8cU:
        case 0x8dU:
            return txt(hex_pair_lower(a, b));
        case 0x8eU:
            return txt(ascii2(a, b));
        case 0x8fU:
            return num((bf - 128.0) * af * 0.01, "");
        case 0x90U:
            return num(bf * af * 0.01, "l/h");
        case 0x91U:
            return num(bf * af * 0.01, "l/100");
        case 0x92U:
            return num((bf - 128.0) * af * 0.0001 + 1.0, "");
        case 0x93U:
            return txt(hex_pair_lower(a, b));
        case 0x94U:
            return num((bf - 128.0) * af * 0.25, "");
        case 0x95U:
            return num((bf - 100.0) * af * 0.1, "");
        case 0x96U:
            return num(static_cast<double>(ba16(a, b)) * 0.00555555, "g/s");
        case 0x97U:
            return num((bf - 128.0) * af * 0.01, "");
        case 0x98U:
            return num(af * bf * 0.025, "");
        case 0x99U:
            return num(((bf - 128.0) * af) / 255.0, "");
        case 0x9aU:
            return num(af * bf, "");
        case 0x9bU:
            return num(af * bf * 0.01 - 90.0, "");
        case 0x9cU:
        case 0x9dU:
            return num(static_cast<double>(ab16(a, b)), "cm");
        case 0x9eU:
            return num(static_cast<double>(ab16(a, b)) * 0.01, "km/h");
        case 0x9fU:
            return num(static_cast<double>(ba16(a, b)) * 0.1 - 3251.2, "");
        // 0xa0: reserved -> falls through to make_raw.
        case 0xa1U:
            return txt(bits8(b));
        case 0xa2U:
            return num(af * bf * 0.448, "");
        case 0xa3U: {
            std::array<char, 16> buf{};
            const int n = std::snprintf(
                buf.data(), buf.size(), "%u:%02u", static_cast<unsigned>(a), static_cast<unsigned>(b));
            return txt((n > 0) ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string{});
        }
        case 0xa4U:
            if (b >= 0x65U && b <= 0xc8U) {
                return num(static_cast<double>(static_cast<std::uint8_t>(b - 100U)), "%");
            }
            if (b == 0xffU) {
                return txt("XXX");
            }
            return num(bf, "%");
        case 0xa5U:
            return num(static_cast<double>(ba16(a, b)) - 32768.0, "mA");
        case 0xa6U: {
            const std::int32_t term = (a < 0x80U)
                ? static_cast<std::int32_t>(a & 3U)
                : -static_cast<std::int32_t>((static_cast<std::uint8_t>(~a) & 3U)) - 1;
            return num(static_cast<double>(term) * 640.0 + bf * 2.5, "");
        }
        case 0xa7U:
            return num(af * 0.25490196 * bf * 0.003921568627, "mOhm");
        default:
            return make_raw(raw_type, a, b);
    }
}

Result<MeasuringGroup> parse_measuring_reply(std::span<const std::uint8_t> reply) {
    if (reply.size() < 2U) {
        return Error::protocol("Not a measuring-block reply (want 0x61 ...): [" + format_hex_bytes(reply) + "]");
    }
    MED9_TRY(sid, proto::read_u8(reply, 0U));
    if (sid != 0x61U) {
        return Error::protocol("Not a measuring-block reply (want 0x61 ...): [" + format_hex_bytes(reply) + "]");
    }
    MED9_TRY(group, proto::read_u8(reply, 1U));

    MeasuringGroup out;
    out.group = group;
    out.fields.reserve(kMaxDisplayedFields);

    std::size_t offset = 2U;
    while (offset + 3U <= reply.size() && out.fields.size() < kMaxDisplayedFields) {
        MED9_TRY(t, proto::read_u8(reply, offset));
        MED9_TRY(a, proto::read_u8(reply, offset + 1U));
        MED9_TRY(b, proto::read_u8(reply, offset + 2U));
        out.fields.push_back(decode_field(t, a, b));
        offset += 3U;
    }
    return out;
}

std::uint8_t decimals_for(std::uint8_t raw_type) noexcept {
    switch (raw_type) {
        case 0x01U:
        case 0x24U:
        case 0x29U:
        case 0x2cU:
        case 0x32U:
        case 0x36U:
        case 0x38U:
        case 0x39U:
        case 0x40U:
        case 0x47U:
        case 0x4aU:
        case 0x4bU:
        case 0x4cU:
        case 0x4fU:
        case 0x59U:
        case 0x5cU:
        case 0x61U:
        case 0x62U:
        case 0x63U:
        case 0x68U:
        case 0x6fU:
        case 0x72U:
        case 0x73U:
        case 0x74U:
        case 0x7dU:
        case 0x80U:
        case 0x9aU:
        case 0x9bU:
        case 0x9cU:
        case 0x9dU:
        case 0xa4U:
        case 0xa5U:
            return 0U;

        case 0x06U:
        case 0x0fU:
        case 0x16U:
        case 0x19U:
        case 0x1fU:
        case 0x23U:
        case 0x26U:
        case 0x33U:
        case 0x35U:
        case 0x37U:
        case 0x3cU:
        case 0x42U:
        case 0x44U:
        case 0x45U:
        case 0x46U:
        case 0x48U:
        case 0x49U:
        case 0x4dU:
        case 0x50U:
        case 0x51U:
        case 0x52U:
        case 0x53U:
        case 0x55U:
        case 0x58U:
        case 0x67U:
        case 0x69U:
        case 0x71U:
        case 0x77U:
        case 0x7aU:
        case 0x85U:
        case 0x89U:
        case 0x92U:
        case 0x96U:
        case 0x97U:
        case 0x98U:
        case 0x99U:
        case 0x9eU:
            return 2U;

        case 0x0bU:
        case 0x15U:
        case 0x18U:
        case 0x2eU:
        case 0x3dU:
        case 0x54U:
        case 0x5dU:
        case 0x65U:
        case 0x70U:
        case 0x82U:
        case 0x8aU:
        case 0xa2U:
            return 3U;

        case 0x3bU:
            return 4U;

        default:
            return 1U;
    }
}

std::string_view default_label(std::uint8_t raw_type) noexcept {
    if (raw_type < kTypeLabelUnit.size()) {
        const std::string_view label = kTypeLabelUnit.at(raw_type).label;
        if (!trim_ascii(label).empty()) {
            return label;
        }
    }
    return "Value";
}

std::string_view default_unit(std::uint8_t raw_type) noexcept {
    if (raw_type < kTypeLabelUnit.size()) {
        return kTypeLabelUnit.at(raw_type).unit;
    }
    return "";
}

std::string_view display_unit(const MeasuringField& field) noexcept {
    if (!field.unit.empty()) {
        return field.unit;
    }
    if (field.known && !field.text.has_value()) {
        return trim_ascii(default_unit(field.raw_type));
    }
    return "";
}

std::string format_fixed(double value, std::uint8_t decimals) {
    if (!std::isfinite(value)) {
        return {};
    }
    if (value == 0.0) {
        value = 0.0; // clear -0.0
    }
    std::string out;
    std::array<char, 64> buf{};
    const auto [ptr, ec] = std::to_chars(
        buf.data(),
        buf.data() + buf.size(),
        value,
        std::chars_format::fixed,
        static_cast<int>(decimals));
    if (ec == std::errc{}) {
        out.assign(buf.data(), ptr);
    } else if (ec == std::errc::value_too_large) {
        // Worst-case finite double (~1.8e308) with uint8_t decimals (<=255) fits within 566 chars.
        std::string dyn(600U, '\0');
        const auto [dptr, dec] = std::to_chars(
            dyn.data(),
            dyn.data() + dyn.size(),
            value,
            std::chars_format::fixed,
            static_cast<int>(decimals));
        if (dec != std::errc{}) {
            return {};
        }
        dyn.resize(static_cast<std::size_t>(dptr - dyn.data()));
        out = std::move(dyn);
    } else {
        return {};
    }
    // Avoid "-0" or "-0.00" when a tiny negative value rounds to zero.
    if (!out.empty() && out.front() == '-') {
        bool all_zero = true;
        for (std::size_t i = 1U; i < out.size(); ++i) {
            const char c = out.at(i);
            if (c != '0' && c != '.') {
                all_zero = false;
                break;
            }
        }
        if (all_zero) {
            out.erase(out.begin());
        }
    }
    return out;
}

std::string format_field_value(const MeasuringField& field, const DiagCatalog* catalog) {
    if (field.raw_type == 0x25U) {
        const std::uint16_t code = ab16(field.a, field.b);
        if (code == 0U) {
            return " ";
        }
        if (catalog != nullptr) {
            if (const auto status = catalog->measuring_status(code); status.has_value()) {
                return std::string{*status};
            }
            return format_status_fallback("TNF", field.a, field.b);
        }
        return format_status_fallback("TXT", field.a, field.b);
    }
    if (field.text.has_value()) {
        return *field.text;
    }
    return format_fixed(field.value, decimals_for(field.raw_type));
}

} // namespace med9::diag
