// SPDX-License-Identifier: MIT
#include "displaylightkcm.h"

#include <KLocalizedString>
#include <KPluginFactory>
#include <KScreen/Config>
#include <KScreen/GetConfigOperation>
#include <KScreen/Output>
#include <KScreen/SetConfigOperation>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaProperty>
#include <QProcess>
#include <QQmlEngine>
#include <QStandardPaths>
#include <QTextStream>

#include <algorithm>
#include <array>
#include <cmath>

#include "kbd-config.h"
#include "profiles.h"

K_PLUGIN_CLASS_WITH_JSON(DisplayLightKcm, "kcm_aurora_display_light.json")

namespace
{
constexpr int Points = 5;
constexpr std::array<double, Points> PointLux = {DL_POINT_LUX};
constexpr double MinNits = 1; // the panel's lowest level above off, as the service uses
constexpr double DefaultMaxNits = 500;

struct Profile {
    const char *name;
    std::array<double, Points> nits;
};

#define DL_KCM_PROFILE(name, ...) Profile{#name, {__VA_ARGS__}},
constexpr Profile Profiles[] = {DL_PROFILES(DL_KCM_PROFILE)};

double perceptual(double nits, double max)
{
    nits = std::clamp(nits, MinNits, max);
    return std::log(nits / MinNits) / std::log(max / MinNits);
}

double fromPerceptual(double p, double max)
{
    return MinNits * std::pow(max / MinNits, std::clamp(p, 0.0, 1.0));
}

double luxX(double lux)
{
    return std::log10(1 + std::clamp(lux, PointLux.front(), PointLux.back()));
}

KScreen::OutputPtr builtInScreen(const KScreen::ConfigPtr &config)
{
    if (!config) {
        return {};
    }
    for (const KScreen::OutputPtr &output : config->outputs()) {
        if (output->type() == KScreen::Output::Panel && output->isConnected()) {
            return output;
        }
    }
    return {};
}

bool hasPlasmaAutoBrightness(const KScreen::OutputPtr &output)
{
    return output && output->capabilities().testFlag(KScreen::Output::Capability::AutomaticBrightness);
}
}

DisplayLightKcm::DisplayLightKcm(QObject *parent, const KPluginMetaData &data)
    : KQuickManagedConfigModule(parent, data)
    , m_settings(new DisplayLightSettings(this))
    , m_kbdLight(QStandardPaths::findExecutable(QStringLiteral("aurora-kbd-light")))
    , m_kbdIdleSaved(KBD_IDLE_DEFAULT)
    , m_kbdIdle(KBD_IDLE_DEFAULT)
{
    qmlRegisterAnonymousType<DisplayLightSettings>("org.aurora.displaylight", 1);
    qmlRegisterUncreatableType<DisplayLightKcm>("org.aurora.displaylight", 1, 0, "DisplayLightKcm", QStringLiteral("the page's module, for its enums"));
    setButtons(Apply | Default);

    readStatus();
    readLearned();
    connect(&m_statusTimer, &QTimer::timeout, this, &DisplayLightKcm::readStatus);
    m_statusTimer.start(1000);

    // The service writes the file by renaming a new one over it: watch the directory.
    const QString dir = QFileInfo(learnedPath()).absolutePath();
    QDir().mkpath(dir);
    m_learnedWatcher.addPath(dir);
    connect(&m_learnedWatcher, &QFileSystemWatcher::directoryChanged, this, &DisplayLightKcm::readLearned);

    // the service's on/off is part of the mode (Default and Reset change it too)
    const QMetaObject *settingsMeta = m_settings->metaObject();
    const QMetaProperty enabled = settingsMeta->property(settingsMeta->indexOfProperty("enabled"));
    if (enabled.hasNotifySignal()) {
        connect(m_settings, enabled.notifySignal(), this, metaObject()->method(metaObject()->indexOfSignal("modeChanged()")));
    }
    readScreens();
    readKeyboardIdle();
}

void DisplayLightKcm::readKeyboardIdle()
{
    double idle = KBD_IDLE_DEFAULT;
    // missing, unset or invalid: the service uses the default too
    kbd_conf_read_idle(KBD_CONF_PATH, &idle);
    m_kbdIdleSaved = m_kbdIdle = idle;
    m_kbdIdleOverridden = kbd_env_overrides_idle(KBD_ENV_PATH) > 0;
    Q_EMIT keyboardIdleChanged();
}

void DisplayLightKcm::applyKeyboardIdle()
{
    if (m_kbdLight.isEmpty() || m_kbdIdleApplying) {
        return;
    }
    m_kbdIdleApplying = true;
    auto *setter = new QProcess(this);
    setter->setProcessChannelMode(QProcess::MergedChannels);
    connect(setter, &QProcess::finished, this, [this, setter](int code, QProcess::ExitStatus status) {
        setter->deleteLater();
        m_kbdIdleApplying = false;
        const double wanted = m_kbdIdle;
        if (status == QProcess::NormalExit && code == 0) {
            m_kbdIdleError.clear();
        } else {
            // 126/127 from pkexec: not authorized or dismissed
            const QString out = QString::fromLocal8Bit(setter->readAll()).trimmed();
            m_kbdIdleError = out.isEmpty() || code == 126 || code == 127 ? i18n("The keyboard backlight setting was not changed.") : out;
        }
        readKeyboardIdle(); // what the file has now
        m_kbdIdle = wanted; // still the choice on the page; Apply stays on if it didn't take
        Q_EMIT keyboardIdleChanged();
        settingsChanged();
    });
    connect(setter, &QProcess::errorOccurred, this, [this, setter](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) {
            return;
        }
        setter->deleteLater();
        m_kbdIdleApplying = false;
        m_kbdIdleError = i18n("Could not run %1.", m_kbdLight);
        Q_EMIT keyboardIdleChanged();
        settingsChanged();
    });
    setter->start(m_kbdLight, {QStringLiteral("--set-idle"), QString::number(m_kbdIdle)});
}

bool DisplayLightKcm::keyboardAvailable() const
{
    return !m_kbdLight.isEmpty();
}

double DisplayLightKcm::keyboardIdle() const
{
    return m_kbdIdle;
}

void DisplayLightKcm::setKeyboardIdle(double seconds)
{
    double checked;
    if (kbd_parse_idle(QByteArray::number(seconds, 'g', 10).constData(), &checked) || checked == m_kbdIdle) {
        return;
    }
    m_kbdIdle = checked;
    Q_EMIT keyboardIdleChanged();
    settingsChanged();
}

bool DisplayLightKcm::keyboardIdleOverridden() const
{
    return m_kbdIdleOverridden;
}

QString DisplayLightKcm::keyboardIdleError() const
{
    return m_kbdIdleError;
}

void DisplayLightKcm::readScreens()
{
    auto *op = new KScreen::GetConfigOperation(KScreen::ConfigOperation::NoEDID, this);
    connect(op, &KScreen::ConfigOperation::finished, this, [this](KScreen::ConfigOperation *op) {
        const KScreen::OutputPtr screen = op->hasError() ? KScreen::OutputPtr() : builtInScreen(op->config());
        const bool wasSaveNeeded = m_plasmaWanted != m_plasmaOn;
        m_plasmaAvailable = hasPlasmaAutoBrightness(screen);
        m_plasmaOn = m_plasmaAvailable && screen->automaticBrightness();
        if (!wasSaveNeeded) {
            m_plasmaWanted = m_plasmaOn;
        }
        Q_EMIT modeChanged();
        settingsChanged();
    });
}

void DisplayLightKcm::applyPlasma(bool on)
{
    // from a fresh copy, so that nothing else changed on the screens since the page opened is undone
    auto *get = new KScreen::GetConfigOperation(KScreen::ConfigOperation::NoEDID, this);
    connect(get, &KScreen::ConfigOperation::finished, this, [this, on](KScreen::ConfigOperation *get) {
        const KScreen::OutputPtr screen = get->hasError() ? KScreen::OutputPtr() : builtInScreen(get->config());
        if (!hasPlasmaAutoBrightness(screen)) {
            readScreens();
            return;
        }
        if (screen->automaticBrightness() == on) {
            readScreens();
            return;
        }
        screen->setAutomaticBrightness(on);
        auto *set = new KScreen::SetConfigOperation(get->config(), this);
        connect(set, &KScreen::ConfigOperation::finished, this, [this](KScreen::ConfigOperation *set) {
            if (set->hasError()) {
                qWarning("could not change Plasma's automatic brightness: %s", qPrintable(set->errorString()));
            }
            readScreens();
        });
    });
}

DisplayLightKcm::Mode DisplayLightKcm::mode() const
{
    if (m_plasmaWanted) {
        return Plasma;
    }
    return m_settings->enabled() ? Aurora : Off;
}

void DisplayLightKcm::setMode(Mode mode)
{
    if (mode == this->mode()) {
        return;
    }
    m_plasmaWanted = mode == Plasma && m_plasmaAvailable;
    m_settings->setEnabled(mode == Aurora);
    Q_EMIT modeChanged();
    settingsChanged();
}

bool DisplayLightKcm::plasmaAvailable() const
{
    return m_plasmaAvailable;
}

void DisplayLightKcm::load()
{
    KQuickManagedConfigModule::load();
    m_plasmaWanted = m_plasmaOn;
    Q_EMIT modeChanged();
    readScreens();
    m_kbdIdleError.clear();
    readKeyboardIdle();
}

void DisplayLightKcm::save()
{
    // this service's settings first: choosing Plasma's turns this one off before Plasma's starts
    KQuickManagedConfigModule::save();
    if (m_plasmaWanted != m_plasmaOn) {
        applyPlasma(m_plasmaWanted);
    }
    if (m_kbdIdle != m_kbdIdleSaved) {
        applyKeyboardIdle();
    }
}

void DisplayLightKcm::defaults()
{
    KQuickManagedConfigModule::defaults();
    m_plasmaWanted = false;
    Q_EMIT modeChanged();
    m_kbdIdle = KBD_IDLE_DEFAULT;
    Q_EMIT keyboardIdleChanged();
    settingsChanged();
}

bool DisplayLightKcm::isSaveNeeded() const
{
    return m_plasmaWanted != m_plasmaOn || (keyboardAvailable() && m_kbdIdle != m_kbdIdleSaved);
}

bool DisplayLightKcm::isDefaults() const
{
    return !m_plasmaWanted && (!keyboardAvailable() || m_kbdIdle == KBD_IDLE_DEFAULT);
}

DisplayLightSettings *DisplayLightKcm::settings() const
{
    return m_settings;
}

QString DisplayLightKcm::statusPath() const
{
    return QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + QStringLiteral("/aurora-display-light/status");
}

QString DisplayLightKcm::learnedPath() const
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) + QStringLiteral("/aurora-display-light/learned");
}

void DisplayLightKcm::readStatus()
{
    QVariantMap status;
    QFile file(statusPath());

    // A status older than a few seconds is from a service that is no longer running.
    if (file.open(QIODevice::ReadOnly) && QFileInfo(file).lastModified().secsTo(QDateTime::currentDateTime()) < 5) {
        QTextStream in(&file);
        while (!in.atEnd()) {
            const QString line = in.readLine();
            const qsizetype eq = line.indexOf(QLatin1Char('='));
            if (eq <= 0) {
                continue;
            }
            const QString key = line.left(eq);
            const QString value = line.mid(eq + 1);
            bool number = false;
            const double d = value.toDouble(&number);
            status.insert(key, number && std::isfinite(d) ? QVariant(d) : QVariant(value));
        }
    }
    if (status != m_status) {
        m_status = status;
        Q_EMIT statusChanged();
    }
}

QVariantMap DisplayLightKcm::status() const
{
    return m_status;
}

bool DisplayLightKcm::running() const
{
    const QString state = m_status.value(QStringLiteral("state")).toString();
    return !state.isEmpty() && state != QLatin1String("stopped");
}

double DisplayLightKcm::maxNits() const
{
    const double max = m_status.value(QStringLiteral("max")).toDouble();
    return max > MinNits ? max : DefaultMaxNits;
}

QVariantList DisplayLightKcm::pointLux() const
{
    QVariantList lux;
    for (double l : PointLux) {
        lux.append(l);
    }
    return lux;
}

QVariantList DisplayLightKcm::profileNits(const QString &profile) const
{
    QVariantList nits;
    for (const Profile &p : Profiles) {
        if (profile == QLatin1String(p.name)) {
            for (double n : p.nits) {
                nits.append(std::min(n, maxNits()));
            }
            return nits;
        }
    }
    const double last[Points] = {m_settings->darkNits(), m_settings->dimNits(), m_settings->indoorNits(), m_settings->brightNits(), m_settings->daylightNits()};
    double floor = MinNits;
    for (double n : last) {
        // as the service reads it: never falling as the light rises, within the panel
        floor = std::max(floor, std::min(n, maxNits()));
        nits.append(floor);
    }
    return nits;
}

void DisplayLightKcm::readLearned()
{
    QHash<QString, QVariantList> learned;
    QFile file(learnedPath());
    if (file.open(QIODevice::ReadOnly)) {
        QTextStream in(&file);
        while (!in.atEnd()) {
            const QStringList fields = in.readLine().split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (fields.size() != Points + 1) {
                continue;
            }
            QVariantList offsets;
            for (int i = 0; i < Points; i++) {
                offsets.append(std::clamp(fields[i + 1].toDouble(), -1.0, 1.0));
            }
            learned.insert(fields.first().toLower(), offsets);
        }
    }
    if (learned != m_learned) {
        m_learned = learned;
        Q_EMIT learnedChanged();
    }
}

QVariantList DisplayLightKcm::learnedOffsets(const QString &profile) const
{
    QVariantList none;
    for (int i = 0; i < Points; i++) {
        none.append(0.0);
    }
    return m_learned.value(profile.toLower(), none);
}

bool DisplayLightKcm::hasLearned() const
{
    return !m_learned.isEmpty();
}

double DisplayLightKcm::curveNits(const QString &profile, double lux, bool withLearned) const
{
    const QVariantList nits = profileNits(profile);
    const QVariantList offsets = withLearned ? learnedOffsets(profile) : QVariantList();
    const double max = maxNits();
    const double x = luxX(lux);
    int j = 0;
    while (j < Points - 2 && x > luxX(PointLux[j + 1])) {
        j++;
    }
    const double f = std::clamp((x - luxX(PointLux[j])) / (luxX(PointLux[j + 1]) - luxX(PointLux[j])), 0.0, 1.0);
    const double learnedFloor = perceptual(DL_LEARN_MIN_NITS, max);
    auto point = [&](int i) {
        const double base = perceptual(nits[i].toDouble(), max);
        const double offset = offsets.isEmpty() ? 0 : offsets[i].toDouble();
        const double lo = offset < 0 ? std::min(base, learnedFloor) : 0.0;
        return std::clamp(base + offset, lo, 1.0);
    };
    return fromPerceptual(point(j) * (1 - f) + point(j + 1) * f, max);
}

void DisplayLightKcm::copyToCustom(const QString &profile)
{
    std::array<double, Points> nits;
    for (int i = 0; i < Points; i++) {
        nits[i] = std::round(curveNits(profile, PointLux[i], true));
    }
    m_settings->setDarkNits(nits[0]);
    m_settings->setDimNits(nits[1]);
    m_settings->setIndoorNits(nits[2]);
    m_settings->setBrightNits(nits[3]);
    m_settings->setDaylightNits(nits[4]);
}

void DisplayLightKcm::forgetLearned()
{
    QFile::remove(learnedPath());
    readLearned();
}

#include "displaylightkcm.moc"
