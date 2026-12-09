// Theme watching follows Omacut (MIT, David Heinemeier Hansson).
#include "theme.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>
#include <algorithm>
#include <cmath>

namespace {

const QHash<QString, QColor> &fallbackColors() {
    static const QHash<QString, QColor> colors{
        {"accent", QColor("#FFD60A")},    {"background", QColor("#0e0e10")}, {"foreground", QColor("#e6e6e9")},
        {"selection", QColor("#3a3a40")}, {"muted", QColor("#5c5c66")},      {"red", QColor("#f7768e")},
        {"green", QColor("#9ece6a")},     {"yellow", QColor("#e0af68")},     {"orange", QColor("#ff9e64")},
        {"blue", QColor("#7aa2f7")},      {"magenta", QColor("#bb9af7")},    {"cyan", QColor("#7dcfff")},
    };
    return colors;
}

const QHash<QString, QColor> &darkInkColors() {
    static const QHash<QString, QColor> colors{
        {"accent", QColor("#6C9EFF")},
        {"background", QColor("#0E1016")},
        {"darker_background", QColor("#0A0C11")},
        {"lighter_background", QColor("#151925")},
        {"foreground", QColor("#D6DAE4")},
        {"dark_foreground", QColor("#8B93A6")},
        {"muted", QColor("#7C8497")},
        {"selection", QColor("#2A3150")},
        {"border", QColor("#232838")},
        {"border_strong", QColor("#2E3448")},
        {"red", QColor("#F2777A")},
        {"yellow", QColor("#E5C07B")},
        {"green", QColor("#A7D46F")},
        {"orange", QColor("#FFA266")},
        {"blue", QColor("#6C9EFF")},
        {"magenta", QColor("#C39BFF")},
        {"cyan", QColor("#7DCFFF")},
    };
    return colors;
}

const QHash<QString, QColor> &lightPaperColors() {
    static const QHash<QString, QColor> colors{
        {"accent", QColor("#2F5FD0")},
        {"background", QColor("#FAFAF7")},
        {"darker_background", QColor("#F0F0EB")},
        {"lighter_background", QColor("#EAEAE4")},
        {"foreground", QColor("#1F2330")},
        {"dark_foreground", QColor("#5B6273")},
        {"muted", QColor("#767D8E")},
        {"selection", QColor("#D3DDF8")},
        {"border", QColor("#D9D9D2")},
        {"border_strong", QColor("#C4C4BC")},
        {"red", QColor("#B83A3E")},
        {"yellow", QColor("#8A6200")},
        {"green", QColor("#39761D")},
        {"orange", QColor("#B86018")},
        {"blue", QColor("#2F5FD0")},
        {"magenta", QColor("#7C4DFF")},
        {"cyan", QColor("#0E7490")},
    };
    return colors;
}

const QList<QStringList> &aliases() {
    static const QList<QStringList> aliases{
        {"background", "bg", "color0"}, {"foreground", "fg", "color7"}, {"red", "color1"},
        {"green", "color2"}, {"yellow", "color3"}, {"blue", "color4"}, {"magenta", "color5", "purple"},
        {"cyan", "color6"}, {"muted", "color8", "dark_foreground"},
        {"selection", "selection_background", "color8", "background"}, {"orange", "yellow"},
    };
    return aliases;
}

double luminance(const QColor &c) {
    auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
    return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
}

} // namespace

Theme::Theme(const QString &directory, QObject *parent, const QString &hyprctl, const QString &hyprlandEvents,
             const QString &shellTomlPath)
    : QObject(parent),
      m_directory(directory.isEmpty() ? QDir::homePath() + "/.local/state/omarchy/current" : directory),
      m_shellTomlPath(!shellTomlPath.isEmpty() ? shellTomlPath
                      : directory.isEmpty()   ? QDir::homePath() + "/.config/omarchy/shell.toml"
                                              : directory + "/shell.toml") {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_debounce, &QTimer::timeout, this, &Theme::reload);

    const bool hyprland = directory.isEmpty() && !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE");
    m_hyprctl = !hyprctl.isEmpty() ? hyprctl : hyprland ? QStandardPaths::findExecutable("hyprctl") : QString();
    m_roundingTimeout.setSingleShot(true);
    m_roundingTimeout.setInterval(500);
    connect(&m_roundingTimeout, &QTimer::timeout, &m_roundingProcess, &QProcess::kill);
    connect(&m_roundingProcess, &QProcess::errorOccurred, this, [this] { m_roundingTimeout.stop(); });
    connect(&m_roundingProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_roundingTimeout.stop();
        const auto value = QJsonDocument::fromJson(m_roundingProcess.readAllStandardOutput()).object().value("int");
        if (code == 0 && status == QProcess::NormalExit && value.isDouble() && value.toInt(-1) >= 0
            && value.toInt() != m_radius) {
            m_radius = value.toInt();
            emit changed();
        }
        if (m_roundingAgain) {
            m_roundingAgain = false;
            refreshRounding();
        }
    });

    const QString events = !hyprlandEvents.isEmpty() ? hyprlandEvents
                         : hyprland ? qEnvironmentVariable("XDG_RUNTIME_DIR") + "/hypr/"
                                          + qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE") + "/.socket2.sock"
                                    : QString();
    connect(&m_events, &QLocalSocket::readyRead, this, [this] {
        while (m_events.canReadLine())
            if (m_events.readLine().startsWith("configreloaded>>"))
                refreshRounding();
    });
    connect(&m_events, &QLocalSocket::connected, this, [this] {
        m_reconnect.setInterval(1000);
        refreshRounding();
    });
    m_reconnect.setSingleShot(true);
    m_reconnect.setInterval(1000);
    connect(&m_events, &QLocalSocket::disconnected, &m_reconnect, qOverload<>(&QTimer::start));
    connect(&m_events, &QLocalSocket::errorOccurred, &m_reconnect, qOverload<>(&QTimer::start));
    connect(&m_reconnect, &QTimer::timeout, this, [this, events] {
        m_reconnect.setInterval(std::min(m_reconnect.interval() * 2, 60000));
        m_events.abort();
        m_events.connectToServer(events, QIODevice::ReadOnly);
    });
    if (!events.isEmpty())
        m_events.connectToServer(events, QIODevice::ReadOnly);
    refreshRounding();
    reload();
}

Theme::~Theme() {
    m_events.disconnect();
    m_roundingProcess.disconnect();
    if (m_roundingProcess.state() != QProcess::NotRunning) {
        m_roundingProcess.kill();
        m_roundingProcess.waitForFinished(1000);
    }
}

void Theme::setThemeMode(const QString &mode) {
    const QString normalized = (mode == "dark" || mode == "light") ? mode : QString("omarchy");
    if (m_themeMode != normalized) {
        m_themeMode = normalized;
        emit changed();
    }
}

void Theme::refreshRounding() {
    if (m_hyprctl.isEmpty())
        return;
    if (m_roundingProcess.state() != QProcess::NotRunning) {
        m_roundingAgain = true;
        return;
    }
    m_roundingProcess.start(m_hyprctl, {"-j", "getoption", "decoration:rounding"});
    m_roundingTimeout.start();
}

Theme::Palette Theme::readThemeColors(const QString &path) {
    Palette palette;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return palette;
    static const QRegularExpression entry(R"re(^\s*([a-z0-9_]+)\s*=\s*(["']?)(#[0-9a-fA-F]{6}|light|dark)\2\s*(#.*)?$)re");
    QHash<QString, QColor> colors;
    QHash<QString, QString> modes;
    while (!file.atEnd()) {
        const auto match = entry.match(QString::fromUtf8(file.readLine()).trimmed());
        if (!match.hasMatch())
            continue;
        const QString key = match.captured(1), value = match.captured(3);
        if (value.startsWith('#'))
            palette.colors.insert(key, QColor(value));
        else
            modes.insert(key, value);
    }
    for (const QStringList &names : aliases())
        for (const QString &name : names.mid(1))
            if (!palette.colors.contains(names.first()) && palette.colors.contains(name))
                palette.colors.insert(names.first(), palette.colors.value(name));

    QString mode = modes.value("mode", modes.value("theme_type"));
    if (mode.isEmpty() && QFileInfo::exists(QFileInfo(path).absolutePath() + "/light.mode"))
        mode = "light";
    if (mode.isEmpty() && palette.colors.contains("background")) {
        const QColor background = palette.colors.value("background");
        mode = background.red() + background.green() + background.blue() > 382 ? "light" : "dark";
    }
    palette.light = mode == "light";
    return palette;
}

bool Theme::light() const {
    if (m_themeMode == "light")
        return true;
    if (m_themeMode == "dark")
        return false;
    return m_light;
}

QColor Theme::color(const QString &key) const {
    if (m_themeMode == "dark") {
        if (const auto it = darkInkColors().constFind(key); it != darkInkColors().constEnd())
            return *it;
        return darkInkColors().value("foreground");
    }
    if (m_themeMode == "light") {
        if (const auto it = lightPaperColors().constFind(key); it != lightPaperColors().constEnd())
            return *it;
        return lightPaperColors().value("foreground");
    }
    if (const auto it = m_colors.constFind(key); it != m_colors.constEnd())
        return *it;
    return fallbackColors().value(key, fallbackColors().value("foreground"));
}

QVariantMap Theme::colors() const {
    QVariantMap out;
    if (m_themeMode == "dark") {
        for (auto it = darkInkColors().begin(); it != darkInkColors().end(); ++it)
            out.insert(it.key(), it.value());
        return out;
    }
    if (m_themeMode == "light") {
        for (auto it = lightPaperColors().begin(); it != lightPaperColors().end(); ++it)
            out.insert(it.key(), it.value());
        return out;
    }
    for (auto it = fallbackColors().begin(); it != fallbackColors().end(); ++it)
        out.insert(it.key(), it.value());
    for (auto it = m_colors.begin(); it != m_colors.end(); ++it)
        out.insert(it.key(), it.value());
    return out;
}

QColor Theme::accentForeground() const {
    return luminance(accent()) > .179 ? QColor("black") : QColor("white");
}

QColor Theme::blend(const QColor &a, const QColor &b, double factor) const {
    const double t = std::clamp(factor, 0.0, 1.0);
    return QColor::fromRgbF(a.redF() * (1.0 - t) + b.redF() * t,
                            a.greenF() * (1.0 - t) + b.greenF() * t,
                            a.blueF() * (1.0 - t) + b.blueF() * t,
                            1.0);
}

QColor Theme::surfaceMuted() const {
    if (m_themeMode == "dark")
        return darkInkColors().value("darker_background");
    if (m_themeMode == "light")
        return lightPaperColors().value("darker_background");
    if (m_colors.contains("darker_background"))
        return m_colors.value("darker_background");
    if (m_colors.contains("dark_background"))
        return m_colors.value("dark_background");
    return blend(background(), light() ? QColor("#000000") : QColor("#000000"), light() ? 0.04 : 0.25);
}

QColor Theme::surfaceRaised() const {
    if (m_themeMode == "dark")
        return darkInkColors().value("lighter_background");
    if (m_themeMode == "light")
        return lightPaperColors().value("lighter_background");
    if (m_colors.contains("lighter_background"))
        return m_colors.value("lighter_background");
    return blend(background(), foreground(), light() ? 0.06 : 0.08);
}

QColor Theme::borderColor() const {
    if (m_themeMode == "dark")
        return darkInkColors().value("border");
    if (m_themeMode == "light")
        return lightPaperColors().value("border");
    return blend(background(), foreground(), light() ? 0.14 : 0.12);
}

QColor Theme::borderStrong() const {
    if (m_themeMode == "dark")
        return darkInkColors().value("border_strong");
    if (m_themeMode == "light")
        return lightPaperColors().value("border_strong");
    return blend(background(), foreground(), light() ? 0.24 : 0.22);
}

QColor Theme::textMuted() const {
    if (m_themeMode == "dark")
        return darkInkColors().value("dark_foreground");
    if (m_themeMode == "light")
        return lightPaperColors().value("dark_foreground");
    if (m_colors.contains("dark_foreground"))
        return m_colors.value("dark_foreground");
    return blend(foreground(), background(), 0.35);
}

QColor Theme::textFaint() const {
    if (m_themeMode == "dark")
        return darkInkColors().value("muted");
    if (m_themeMode == "light")
        return lightPaperColors().value("muted");
    if (m_colors.contains("muted"))
        return m_colors.value("muted");
    return blend(foreground(), background(), 0.52);
}

QColor Theme::selectionBg() const {
    return color("selection");
}

QColor Theme::danger() const {
    return color("red");
}

QColor Theme::warning() const {
    return color("yellow");
}

QColor Theme::success() const {
    return color("green");
}

void Theme::reloadShellFont() {
    int nextSize = 13;
    QString nextMono = "monospace";
    QFile file(m_shellTomlPath);
    if (file.open(QIODevice::ReadOnly)) {
        bool inFont = false;
        static const QRegularExpression sectionRe(R"re(^\s*\[([^\]]+)\]\s*$)re");
        static const QRegularExpression sizeRe(R"re(^\s*base-size\s*=\s*(\d+))re");
        static const QRegularExpression familyRe(R"re(^\s*family\s*=\s*["']([^"']+)["'])re");
        while (!file.atEnd()) {
            const QString line = QString::fromUtf8(file.readLine()).trimmed();
            if (line.isEmpty() || line.startsWith('#'))
                continue;
            if (const auto sec = sectionRe.match(line); sec.hasMatch()) {
                inFont = sec.captured(1).trimmed() == "font";
                continue;
            }
            if (!inFont)
                continue;
            if (const auto sz = sizeRe.match(line); sz.hasMatch())
                nextSize = std::clamp(sz.captured(1).toInt(), 9, 28);
            else if (const auto fam = familyRe.match(line); fam.hasMatch())
                nextMono = fam.captured(1).trimmed();
        }
    }
    if (nextSize != m_textSize || nextMono != m_fontMono) {
        m_textSize = nextSize;
        m_fontMono = nextMono;
        emit changed();
    }
}

void Theme::reload() {
    const auto paths = m_watcher.files() + m_watcher.directories();
    if (!paths.isEmpty())
        m_watcher.removePaths(paths);

    QString ancestor = m_directory;
    while (!QFileInfo::exists(ancestor) && ancestor != "/")
        ancestor = QFileInfo(ancestor).absolutePath();
    QStringList candidates{ancestor, QFileInfo(ancestor).absolutePath(), m_directory,
                           m_directory + "/theme", m_directory + "/theme/colors.toml",
                           m_shellTomlPath, QFileInfo(m_shellTomlPath).absolutePath()};
    candidates.removeDuplicates();
    for (const auto &path : candidates)
        if (QFileInfo::exists(path))
            m_watcher.addPath(path);

    const Palette palette = readThemeColors(m_directory + "/theme/colors.toml");
    const bool light = palette.colors.isEmpty() ? false : palette.light;
    const bool paletteChanged = (palette.colors != m_colors || light != m_light);
    if (paletteChanged) {
        m_colors = palette.colors;
        m_light = light;
    }
    const int oldSize = m_textSize;
    const QString oldMono = m_fontMono;
    reloadShellFont();
    if (paletteChanged && oldSize == m_textSize && oldMono == m_fontMono)
        emit changed();
}
