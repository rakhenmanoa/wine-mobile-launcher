#include "phonefeatures.h"

#include "virtualgamepad.h"

#include <QSocketNotifier>
#include <QTextStream>

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef Q_OS_LINUX
#include <cerrno>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace {
constexpr double kGravity = 9.80665;
constexpr double kPi = 3.14159265358979323846;
}

PhoneFeatures::PhoneFeatures(VirtualGamepad *pad, int rotation, bool vibration, int motionMode,
                             double sensitivity, QObject *parent)
    : QObject(parent)
    , m_pad(pad)
    , m_rotation(rotation)
    , m_vibration(vibration)
    , m_motionMode(std::clamp(motionMode, 0, 2))
    , m_sensitivity(std::clamp(sensitivity, 0.25, 4.0))
{
}

PhoneFeatures::~PhoneFeatures()
{
    m_haptics.stop();
}

void PhoneFeatures::toGameFrame(int rotation, const double in[3], double out[3])
{
    // Même convention que Cemu (WindowSystem rotation) : 90 = image tournée de 90° dans le sens horaire,
    // le haut de l'image est alors le bord droit du téléphone.
    switch (rotation) {
    case 90:
        out[0] = -in[1];
        out[1] = in[0];
        break;
    case 270:
        out[0] = in[1];
        out[1] = -in[0];
        break;
    case 180:
        out[0] = -in[0];
        out[1] = -in[1];
        break;
    default:
        out[0] = in[0];
        out[1] = in[1];
        break;
    }
    out[2] = in[2];
}

void PhoneFeatures::start()
{
    QTextStream err(stderr);
#ifdef Q_OS_LINUX
    if (m_pad && m_pad->fd() >= 0) {
        m_notifier = new QSocketNotifier(m_pad->fd(), QSocketNotifier::Read, this);
        connect(m_notifier, &QSocketNotifier::activated, this, &PhoneFeatures::onPadReadable);
        m_effectTimer.setInterval(40);
        connect(&m_effectTimer, &QTimer::timeout, this, &PhoneFeatures::tickEffects);
        m_effectTimer.start();
    }
#endif
    if (m_vibration) {
        m_haptics.open();
        err << "Vibrations : " << QString::fromStdString(m_haptics.description()) << Qt::endl;
    }
    if (m_motionMode != MotionOff) {
        m_imu.open();
        err << "Mouvement : " << QString::fromStdString(m_imu.description()) << Qt::endl;
        const bool usable = m_motionMode == GyroToRightStick ? m_imu.hasGyroscope() : m_imu.hasAccelerometer();
        if (usable) {
            m_motionTimer.setInterval(10);
            connect(&m_motionTimer, &QTimer::timeout, this, &PhoneFeatures::tickMotion);
            m_motionTimer.start();
        } else {
            err << "Mouvement : capteur nécessaire absent (" 
                << (m_motionMode == GyroToRightStick ? "gyroscope" : "accéléromètre") << "), option ignorée."
                << Qt::endl;
        }
    }
}

void PhoneFeatures::onPadReadable()
{
#ifdef Q_OS_LINUX
    const int fd = m_pad->fd();
    input_event ev;
    while (::read(fd, &ev, sizeof(ev)) == ssize_t(sizeof(ev))) {
        if (ev.type == EV_UINPUT && ev.code == UI_FF_UPLOAD) {
            uinput_ff_upload upload;
            std::memset(&upload, 0, sizeof(upload));
            upload.request_id = ev.value;
            if (::ioctl(fd, UI_BEGIN_FF_UPLOAD, &upload) == 0) {
                Effect effect;
                if (upload.effect.type == FF_RUMBLE) {
                    const double strong = upload.effect.u.rumble.strong_magnitude / 65535.0;
                    const double weak = upload.effect.u.rumble.weak_magnitude / 65535.0;
                    effect.strength = std::max(strong, weak);
                }
                effect.lengthMs = upload.effect.replay.length;
                m_effects.insert(upload.effect.id, effect);
                upload.retval = 0;
                ::ioctl(fd, UI_END_FF_UPLOAD, &upload);
            }
        } else if (ev.type == EV_UINPUT && ev.code == UI_FF_ERASE) {
            uinput_ff_erase erase;
            std::memset(&erase, 0, sizeof(erase));
            erase.request_id = ev.value;
            if (::ioctl(fd, UI_BEGIN_FF_ERASE, &erase) == 0) {
                m_effects.remove(erase.effect_id);
                m_playing.remove(erase.effect_id);
                erase.retval = 0;
                ::ioctl(fd, UI_END_FF_ERASE, &erase);
            }
        } else if (ev.type == EV_FF) {
            if (ev.code == FF_GAIN) {
                m_gain = std::clamp(ev.value / 65535.0, 0.0, 1.0);
            } else if (ev.value > 0) {
                if (m_effects.contains(ev.code)) {
                    QElapsedTimer timer;
                    timer.start();
                    m_playing.insert(ev.code, timer);
                }
            } else {
                m_playing.remove(ev.code);
            }
        }
    }
    updateVibration();
#endif
}

void PhoneFeatures::tickEffects()
{
    // fin des effets à durée limitée ; le renouvellement du vibreur se fait dans updateVibration()
    for (auto it = m_playing.begin(); it != m_playing.end();) {
        const int length = m_effects.value(it.key()).lengthMs;
        if (length > 0 && it.value().elapsed() > length)
            it = m_playing.erase(it);
        else
            ++it;
    }
    updateVibration();
}

void PhoneFeatures::updateVibration()
{
    if (!m_vibration || !m_haptics.isOpen())
        return;
    double strength = 0.0;
    for (auto it = m_playing.constBegin(); it != m_playing.constEnd(); ++it)
        strength = std::max(strength, m_effects.value(it.key()).strength);
    strength *= m_gain;
    if (strength > 0.0)
        m_haptics.start(float(strength));
    else
        m_haptics.stop();
}

void PhoneFeatures::tickMotion()
{
    double acc[3], gyro[3];
    if (!m_imu.read(acc, gyro))
        return;
    double a[3], g[3];
    toGameFrame(m_rotation, acc, a);
    toGameFrame(m_rotation, gyro, g);

    auto clamp1 = [](double v) { return std::clamp(v, -1.0, 1.0); };

    if (m_motionMode == GyroToRightStick) {
        // le biais du gyroscope est suivi lentement tant que le téléphone ne bouge presque pas
        for (int i = 0; i < 3; ++i) {
            if (std::fabs(g[i] - m_gyroBias[i]) < 0.05)
                m_gyroBias[i] += 0.002 * (g[i] - m_gyroBias[i]);
            g[i] -= m_gyroBias[i];
        }
        auto shaped = [this](double rate) {
            constexpr double deadzone = 0.03;   // rad/s
            constexpr double fullScale = 2.0;   // rad/s (environ 115°/s) pour la sensibilité 1
            const double magnitude = std::max(0.0, std::fabs(rate) - deadzone);
            return std::copysign(magnitude * m_sensitivity / fullScale, rate);
        };
        // tourner le téléphone vers la droite (rotation négative autour de la verticale) = viser à droite ;
        // l'écran qui se lève (rotation négative autour de x) = viser en haut, donc stick vers le haut (Y négatif)
        m_pad->setMotionAxis(ABS_RX, clamp1(shaped(-g[1])));
        m_pad->setMotionAxis(ABS_RY, clamp1(shaped(g[0])));
    } else if (m_motionMode == TiltToLeftStick) {
        // a[0] vaut -g·sin(angle) quand le téléphone penche vers la droite (volant tourné à droite)
        const double raw = std::asin(std::clamp(-a[0] / kGravity, -1.0, 1.0));
        m_tilt += 0.3 * (raw - m_tilt); // lissage
        constexpr double deadzone = 3.0 * kPi / 180.0;
        constexpr double fullScale = 40.0 * kPi / 180.0; // butée du stick à 40° pour la sensibilité 1
        const double magnitude = std::max(0.0, std::fabs(m_tilt) - deadzone);
        m_pad->setMotionAxis(ABS_X, clamp1(std::copysign(magnitude * m_sensitivity / fullScale, m_tilt)));
    }
}
