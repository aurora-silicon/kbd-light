// SPDX-License-Identifier: MIT
#pragma once

#include <KQuickManagedConfigModule>
#include <KScreen/Types>
#include <QFileSystemWatcher>
#include <QHash>
#include <QString>
#include <QTimer>
#include <QVariantMap>

#include "displaylightsettings.h" // generated from the .kcfgc; a complete type for the property

/*
 * System Settings page for aurora-display-light. The settings themselves are
 * plain KConfig entries (aurora-display-lightsettings.kcfg) that the service
 * re-reads when the file changes; this class adds what QML can't do alone:
 * the built-in profiles, the adjustments the service has learned, its live
 * status, and the curve for drawing. It is also where the user picks which
 * automatic brightness drives the built-in screen: this one, Plasma's own
 * (KWin's, which Display Configuration also switches), or none. Choosing one
 * turns the other off, so they never run together.
 *
 * It also has the keyboard backlight's one setting, when aurora-kbd-light is
 * installed: how long without input before it turns off. That is a system
 * setting (/etc/aurora-kbd-light.conf, read here); Apply changes it with
 * `aurora-kbd-light --set-idle`, which asks polkit.
 */
class DisplayLightKcm : public KQuickManagedConfigModule
{
    Q_OBJECT
    Q_PROPERTY(DisplayLightSettings *settings READ settings CONSTANT)
    Q_PROPERTY(QVariantMap status READ status NOTIFY statusChanged)
    Q_PROPERTY(bool running READ running NOTIFY statusChanged)
    Q_PROPERTY(double maxNits READ maxNits NOTIFY statusChanged)
    Q_PROPERTY(QVariantList pointLux READ pointLux CONSTANT)
    Q_PROPERTY(bool hasLearned READ hasLearned NOTIFY learnedChanged)
    Q_PROPERTY(Mode mode READ mode WRITE setMode NOTIFY modeChanged)
    Q_PROPERTY(bool plasmaAvailable READ plasmaAvailable NOTIFY modeChanged)
    Q_PROPERTY(bool keyboardAvailable READ keyboardAvailable CONSTANT)
    /* Seconds without input before the keyboard backlight turns off; 0: never. */
    Q_PROPERTY(double keyboardIdle READ keyboardIdle WRITE setKeyboardIdle NOTIFY keyboardIdleChanged)
    /* The service's environment sets the timeout, so this setting has no effect. */
    Q_PROPERTY(bool keyboardIdleOverridden READ keyboardIdleOverridden NOTIFY keyboardIdleChanged)
    Q_PROPERTY(QString keyboardIdleError READ keyboardIdleError NOTIFY keyboardIdleChanged)

public:
    enum Mode {
        Off,
        Aurora, // this service, with this page's settings
        Plasma, // KWin's own automatic brightness
    };
    Q_ENUM(Mode)

    DisplayLightKcm(QObject *parent, const KPluginMetaData &data);

    DisplayLightSettings *settings() const;
    QVariantMap status() const;
    bool running() const;
    double maxNits() const;
    QVariantList pointLux() const;
    bool hasLearned() const;
    Mode mode() const;
    void setMode(Mode mode);
    /* Whether Plasma offers automatic brightness for the built-in screen (it has the light sensor). */
    bool plasmaAvailable() const;
    bool keyboardAvailable() const;
    double keyboardIdle() const;
    void setKeyboardIdle(double seconds);
    bool keyboardIdleOverridden() const;
    QString keyboardIdleError() const;

    void load() override;
    void save() override;
    void defaults() override;

    /* The nits of a profile at pointLux, as the page is set now ("custom" reads the unsaved values). */
    Q_INVOKABLE QVariantList profileNits(const QString &profile) const;
    /* What the service has learned for a profile, in the perceptual units it uses, one per point. */
    Q_INVOKABLE QVariantList learnedOffsets(const QString &profile) const;
    /* The curve a profile gives at lux, with or without what has been learned. */
    Q_INVOKABLE double curveNits(const QString &profile, double lux, bool withLearned) const;
    /* Start a custom curve from a profile as it is now, learned adjustments included. */
    Q_INVOKABLE void copyToCustom(const QString &profile);
    /* Forget everything learned, for every profile. */
    Q_INVOKABLE void forgetLearned();

Q_SIGNALS:
    void statusChanged();
    void learnedChanged();
    void modeChanged();
    void keyboardIdleChanged();

protected:
    bool isSaveNeeded() const override;
    bool isDefaults() const override;

private:
    void readScreens();
    void readKeyboardIdle();
    void applyKeyboardIdle();
    void applyPlasma(bool on);
    void readStatus();
    void readLearned();
    QString learnedPath() const;
    QString statusPath() const;

    DisplayLightSettings *m_settings;
    QVariantMap m_status;
    QHash<QString, QVariantList> m_learned; // profile -> offsets, as the service saved them
    QTimer m_statusTimer;
    QFileSystemWatcher m_learnedWatcher;
    bool m_plasmaAvailable = false;
    bool m_plasmaOn = false; // as KWin has it
    bool m_plasmaWanted = false; // as chosen on this page
    QString m_kbdLight; // the aurora-kbd-light program, or empty
    double m_kbdIdleSaved; // as the settings file has it
    double m_kbdIdle; // as chosen on this page
    bool m_kbdIdleOverridden = false;
    bool m_kbdIdleApplying = false;
    QString m_kbdIdleError;
};
