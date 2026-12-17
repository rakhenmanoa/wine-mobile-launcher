#include "virtualgamepad.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QRegion>
#include <QWindow>

#include <cerrno>
#include <cmath>
#include <cstring>

#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

#ifdef HAVE_LAYERSHELLQT
#include <LayerShellQt/Window>
#endif

VirtualGamepad::VirtualGamepad(QObject *parent)
    : QObject(parent)
{
}

VirtualGamepad::~VirtualGamepad()
{
    close();
}

bool VirtualGamepad::layerShellAvailable()
{
#ifdef HAVE_LAYERSHELLQT
    return true;
#else
    return false;
#endif
}

#ifdef Q_OS_LINUX
namespace {
void setupAxis(int fd, int code, int minimum, int maximum, int fuzz, int flat)
{
    uinput_abs_setup setup;
    std::memset(&setup, 0, sizeof(setup));
    setup.code = code;
    setup.absinfo.minimum = minimum;
    setup.absinfo.maximum = maximum;
    setup.absinfo.fuzz = fuzz;
    setup.absinfo.flat = flat;
    ioctl(fd, UI_ABS_SETUP, &setup);
}
} // namespace
#endif

bool VirtualGamepad::open(QString *error)
{
#ifdef Q_OS_LINUX
    if (m_fd >= 0)
        return true;
    // lecture et écriture : les requêtes de retour de force (vibrations) se lisent sur le même descripteur
    // O_CLOEXEC : le descripteur ne doit pas être hérité par les processus
    // enfants (ssccli, wine, etc.), sinon la manette virtuelle survivrait à
    // l'overlay.
    const int fd = ::open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (error)
            *error = QStringLiteral("Manette à l'écran : /dev/uinput inaccessible (%1). "
                                    "Installez la règle udev du paquet puis redémarrez, ou ajoutez-vous au groupe « input ».")
                         .arg(QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }

    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    const int keys[] = {BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR, BTN_SELECT,
                        BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR};
    for (int key : keys)
        ioctl(fd, UI_SET_KEYBIT, key);

    ioctl(fd, UI_SET_EVBIT, EV_ABS);
    for (int code : {ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y})
        ioctl(fd, UI_SET_ABSBIT, code);
    setupAxis(fd, ABS_X, -32768, 32767, 16, 128);
    setupAxis(fd, ABS_Y, -32768, 32767, 16, 128);
    setupAxis(fd, ABS_RX, -32768, 32767, 16, 128);
    setupAxis(fd, ABS_RY, -32768, 32767, 16, 128);
    setupAxis(fd, ABS_Z, 0, 255, 0, 0);
    setupAxis(fd, ABS_RZ, 0, 255, 0, 0);
    setupAxis(fd, ABS_HAT0X, -1, 1, 0, 0);
    setupAxis(fd, ABS_HAT0Y, -1, 1, 0, 0);

    // Vibrations : comme la vraie manette Xbox 360 (FF_RUMBLE). Les requêtes arrivent sur fd(), voir PhoneFeatures.
    ioctl(fd, UI_SET_EVBIT, EV_FF);
    ioctl(fd, UI_SET_FFBIT, FF_RUMBLE);
    ioctl(fd, UI_SET_FFBIT, FF_GAIN);

    uinput_setup setup;
    std::memset(&setup, 0, sizeof(setup));
    setup.ff_effects_max = 16;
    setup.id.bustype = BUS_USB;
    setup.id.vendor = 0x045e;  // Microsoft
    setup.id.product = 0x028e; // Xbox 360 Controller
    setup.id.version = 0x0110;
    std::strncpy(setup.name, "Microsoft X-Box 360 pad", UINPUT_MAX_NAME_SIZE - 1);
    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        if (error)
            *error = QStringLiteral("Manette à l'écran : création de la manette virtuelle impossible (%1).")
                         .arg(QString::fromLocal8Bit(std::strerror(errno)));
        ::close(fd);
        return false;
    }
    m_fd = fd;
    Q_EMIT openedChanged();
    return true;
#else
    if (error)
        *error = QStringLiteral("Manette à l'écran : uniquement sous Linux.");
    return false;
#endif
}

void VirtualGamepad::close()
{
#ifdef Q_OS_LINUX
    if (m_fd < 0)
        return;
    ioctl(m_fd, UI_DEV_DESTROY);
    ::close(m_fd);
    m_fd = -1;
    m_touchAxis.clear();
    m_motionAxis.clear();
    m_lastRaw.clear();
    Q_EMIT openedChanged();
#endif
}

void VirtualGamepad::emitEvent(int type, int code, int value)
{
#ifdef Q_OS_LINUX
    if (m_fd < 0)
        return;
    input_event event;
    std::memset(&event, 0, sizeof(event));
    event.type = type;
    event.code = code;
    event.value = value;
    if (::write(m_fd, &event, sizeof(event)) < 0)
        return;
    event.type = EV_SYN;
    event.code = SYN_REPORT;
    event.value = 0;
    if (::write(m_fd, &event, sizeof(event)) < 0)
        return;
#else
    Q_UNUSED(type)
    Q_UNUSED(code)
    Q_UNUSED(value)
#endif
}

void VirtualGamepad::button(int code, bool pressed)
{
#ifdef Q_OS_LINUX
    emitEvent(EV_KEY, code, pressed ? 1 : 0);
#else
    Q_UNUSED(code)
    Q_UNUSED(pressed)
#endif
}

void VirtualGamepad::goHome()
{
    // Plasma Mobile : « Afficher le bureau » ramène à l'écran d'accueil.
    QString qdbus = QStandardPaths::findExecutable(QStringLiteral("qdbus6"));
    if (qdbus.isEmpty())
        qdbus = QStandardPaths::findExecutable(QStringLiteral("qdbus-qt6"));
    if (qdbus.isEmpty())
        qdbus = QStandardPaths::findExecutable(QStringLiteral("qdbus"));
    if (qdbus.isEmpty())
        return;
    QProcess::startDetached(qdbus,
                            {QStringLiteral("org.kde.kglobalaccel"),
                             QStringLiteral("/component/kwin"),
                             QStringLiteral("org.kde.kglobalaccel.Component.invokeShortcut"),
                             QStringLiteral("Show Desktop")});
}

void VirtualGamepad::axis(int code, double value)
{
    m_touchAxis.insert(code, value);
    pushAxis(code);
}

void VirtualGamepad::setMotionAxis(int code, double value)
{
    m_motionAxis.insert(code, value);
    pushAxis(code);
}

void VirtualGamepad::pushAxis(int code)
{
#ifdef Q_OS_LINUX
    const double touch = m_touchAxis.value(code, 0.0);
    const double motion = m_motionAxis.value(code, 0.0);
    // un stick touché passe devant le mouvement
    const double value = (std::fabs(touch) > 0.05 || motion == 0.0) ? touch : motion;

    int raw = 0;
    switch (code) {
    case ABS_Z:
    case ABS_RZ:
        raw = int(std::lround(qBound(0.0, value, 1.0) * 255.0));
        break;
    case ABS_HAT0X:
    case ABS_HAT0Y:
        raw = int(std::lround(qBound(-1.0, value, 1.0)));
        break;
    default:
        raw = int(std::lround(qBound(-1.0, value, 1.0) * 32767.0));
        break;
    }
    // le mouvement arrive à 100 Hz : on n'envoie que les changements
    const auto last = m_lastRaw.constFind(code);
    if (last != m_lastRaw.constEnd() && last.value() == raw)
        return;
    m_lastRaw.insert(code, raw);
    emitEvent(EV_ABS, code, raw);
#else
    Q_UNUSED(code)
#endif
}

void VirtualGamepad::setupOverlay(QWindow *window)
{
    if (!window)
        return;
#ifdef HAVE_LAYERSHELLQT
    if (auto *layer = LayerShellQt::Window::get(window)) {
        layer->setLayer(LayerShellQt::Window::LayerOverlay);
        layer->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityNone);
        layer->setAnchors(LayerShellQt::Window::Anchors(LayerShellQt::Window::AnchorTop
                                                        | LayerShellQt::Window::AnchorBottom
                                                        | LayerShellQt::Window::AnchorLeft
                                                        | LayerShellQt::Window::AnchorRight));
        layer->setExclusiveZone(-1);
        layer->setScope(QStringLiteral("wml-gamepad"));
    }
#endif
}

void VirtualGamepad::setInputMask(QWindow *window, const QVariantList &rects)
{
    if (!window)
        return;
    QRegion region;
    for (const QVariant &entry : rects) {
        const QVariantMap map = entry.toMap();
        region += QRect(qRound(map.value(QStringLiteral("x")).toDouble()),
                        qRound(map.value(QStringLiteral("y")).toDouble()),
                        qRound(map.value(QStringLiteral("w")).toDouble()),
                        qRound(map.value(QStringLiteral("h")).toDouble()));
    }
    // Un masque vide = pas de masque pour Qt (toute la fenêtre capte les touches) : on garde
    // alors un carré de 1 px pour que le reste de l'écran traverse l'overlay.
    if (region.isEmpty())
        region = QRegion(0, 0, 1, 1);
    window->setMask(region);
}

// Chemin explicite : le lanceur et le processus overlay n'ont pas le même nom
// d'application, donc pas le même dossier AppConfigLocation.
QString VirtualGamepad::layoutPath()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
           + QStringLiteral("/wine-mobile-launcher/gamepad-layout.json");
}

QVariantMap VirtualGamepad::loadLayout() const
{
    QFile file(layoutPath());
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
    return doc.isObject() ? doc.object().toVariantMap() : QVariantMap();
}

void VirtualGamepad::saveLayout(const QVariantMap &layout) const
{
    QDir().mkpath(QFileInfo(layoutPath()).absolutePath());
    if (layout.isEmpty()) {
        QFile::remove(layoutPath());
        return;
    }
    QSaveFile file(layoutPath());
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(QJsonObject::fromVariantMap(layout)).toJson());
    file.commit();
}
