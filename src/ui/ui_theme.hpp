#pragma once

#include "ui_format.hpp"

#include <QFont>
#include <QLabel>
#include <QString>

#include <string>
#include <string_view>

namespace med9::ui {

inline QString to_qstring(std::string_view sv) {
    return QString::fromUtf8(sv.data(), static_cast<int>(sv.size()));
}

inline QString tone_color_hex(Tone tone) {
    switch (tone) {
    case Tone::Neutral:
        return QStringLiteral("#222831");
    case Tone::Ok:
        return QStringLiteral("#157347");
    case Tone::Warning:
        return QStringLiteral("#9A5B00");
    case Tone::Error:
        return QStringLiteral("#B02A37");
    }
    return QStringLiteral("#222831");
}

inline void apply_styled_label(QLabel& label, const StyledText& st, bool bold = false) {
    label.setText(to_qstring(st.text));
    const QString weight = bold ? QStringLiteral("font-weight: 600;") : QStringLiteral("");
    label.setStyleSheet(QStringLiteral("color: %1; %2").arg(tone_color_hex(st.tone), weight));
}

inline QFont monospace_font() {
    QFont font(QStringLiteral("Consolas"));
    font.setStyleHint(QFont::Monospace);
    font.setPointSize(9);
    return font;
}

} // namespace med9::ui
