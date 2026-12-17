#include "gamemanager.h"

#include <QCoreApplication>

#include <cstdio>

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QImageReader>
#include <unistd.h>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScreen>
#include <QStandardPaths>
#include <QStringList>
#include <QSysInfo>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTimer>
#include <QUuid>
#include <memory>

static bool wrapInSway(const QString &program, const QStringList &args,
                       const QString &swayBinary, const QString &tag,
                       QString &outProgram, QStringList &outArgs, QString &error);

namespace {
// Empêche la mise en veille et l'extinction de l'écran tant qu'un jeu tourne :
// inhibitions KDE/freedesktop (écran + gestion d'énergie), liées à la
// connexion D-Bus de l'appli (libérées d'office si elle plante).
struct IdleInhibit {
    quint32 screen = 0;
    quint32 power = 0;
    bool hasScreen = false;
    bool hasPower = false;
};

IdleInhibit acquireIdleInhibit(const QString &reason)
{
    IdleInhibit h;
    const QString app = QStringLiteral("Wine Mobile Launcher");
    QDBusInterface screen(QStringLiteral("org.freedesktop.ScreenSaver"),
                          QStringLiteral("/ScreenSaver"),
                          QStringLiteral("org.freedesktop.ScreenSaver"));
    if (screen.isValid()) {
        const QDBusReply<quint32> r = screen.call(QStringLiteral("Inhibit"), app, reason);
        if (r.isValid()) {
            h.screen = r.value();
            h.hasScreen = true;
        }
    }
    QDBusInterface power(QStringLiteral("org.freedesktop.PowerManagement"),
                         QStringLiteral("/org/freedesktop/PowerManagement/Inhibit"),
                         QStringLiteral("org.freedesktop.PowerManagement.Inhibit"));
    if (power.isValid()) {
        const QDBusReply<quint32> r = power.call(QStringLiteral("Inhibit"), app, reason);
        if (r.isValid()) {
            h.power = r.value();
            h.hasPower = true;
        }
    }
    return h;
}

void releaseIdleInhibit(const IdleInhibit &h)
{
    if (h.hasScreen) {
        QDBusInterface screen(QStringLiteral("org.freedesktop.ScreenSaver"),
                              QStringLiteral("/ScreenSaver"),
                              QStringLiteral("org.freedesktop.ScreenSaver"));
        if (screen.isValid())
            screen.call(QStringLiteral("UnInhibit"), h.screen);
    }
    if (h.hasPower) {
        QDBusInterface power(QStringLiteral("org.freedesktop.PowerManagement"),
                             QStringLiteral("/org/freedesktop/PowerManagement/Inhibit"),
                             QStringLiteral("org.freedesktop.PowerManagement.Inhibit"));
        if (power.isValid())
            power.call(QStringLiteral("UnInhibit"), h.power);
    }
}
} // namespace

namespace {

// Racine des montages utilisateur (gvfs / kio-fuse) pour les dossiers réseau.
QString userRunRoot()
{
    return QStringLiteral("/run/user/") + QString::number(getuid());
}

// Liste des racines contenant des montages réseau (gvfs, kio-fuse…).
QStringList networkMountRoots()
{
    QStringList roots;
    const QString base = userRunRoot();
    roots << base + QStringLiteral("/gvfs");
    QDir baseDir(base);
    const QFileInfoList entries = baseDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo &fi : entries) {
        if (fi.fileName().startsWith(QStringLiteral("kio-fuse-")))
            roots << fi.absoluteFilePath();
    }
    return roots;
}

// Tente de monter un emplacement réseau via gio (utilisateur, sans root).
// Renvoie true si la commande réussit.
bool tryMountRemote(const QString &location)
{
    if (location.isEmpty())
        return false;
    QProcess proc;
    proc.start(QStringLiteral("gio"), {QStringLiteral("mount"), location});
    if (!proc.waitForStarted(3000))
        return false;
    if (!proc.waitForFinished(15000)) {
        proc.kill();
        proc.waitForFinished(1000);
        return false;
    }
    // « déjà monté » renvoie un code non nul mais le montage est disponible ;
    // l'appelant vérifie ensuite les chemins candidats.
    return proc.exitStatus() == QProcess::NormalExit && proc.exitCode() == 0;
}

// Chemins relatifs candidats à l'intérieur d'un montage réseau, selon le schéma.
QStringList candidateRelativePaths(const QUrl &url)
{
    QStringList cands;
    const QString path = url.path();
    if (path.isEmpty())
        return cands;
    cands << path;
    if (url.scheme().compare(QStringLiteral("smb"), Qt::CaseInsensitive) == 0) {
        const QStringList segs = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        if (segs.size() > 1) {
            QStringList rest = segs;
            rest.removeFirst();
            cands << (QLatin1Char('/') + rest.join(QLatin1Char('/')));
        }
    }
    // dédoublonnage
    QStringList unique;
    for (const QString &c : cands) {
        if (!unique.contains(c))
            unique << c;
    }
    return unique;
}

// Convertit un chemin UNC Windows (\\serveur\partage\...) en URL smb://.
QString uncToUrl(const QString &path)
{
    QString p = path;
    while (p.startsWith(QLatin1Char('\\')))
        p.remove(0, 1);
    p.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (p.isEmpty())
        return path;
    return QStringLiteral("smb://") + p;
}

// Échappe/sépare les octets encodés en octal (\040, \032…) de /proc/mounts et
// des champs TXT Avahi.
QString decodeEscapes(const QString &value)
{
    static const QRegularExpression oct(QStringLiteral("\\\\([0-7]{3})"));
    QString result;
    int last = 0;
    QRegularExpressionMatchIterator it = oct.globalMatch(value);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        result += value.mid(last, m.capturedStart() - last);
        result += QChar(m.captured(1).toInt(nullptr, 8));
        last = m.capturedEnd();
    }
    result += value.mid(last);
    return result;
}

struct MountEntry {
    QString source;
    QString mountPoint;
};

// Lecture de la table des montages (rapide, sans stat réseau).
QList<MountEntry> readMounts()
{
    QList<MountEntry> list;
    QFile file(QStringLiteral("/proc/mounts"));
    if (!file.open(QIODevice::ReadOnly))
        return list;
    const QString data = QString::fromLocal8Bit(file.readAll());
    for (const QString &line : data.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        const QStringList fields = line.split(QLatin1Char(' '));
        if (fields.size() < 2)
            continue;
        list.append({decodeEscapes(fields.at(0)), decodeEscapes(fields.at(1))});
    }
    return list;
}

bool localMountpointUsed(int index)
{
    const QString path = QStringLiteral("/mnt/rp_local") + QString::number(index);
    for (const MountEntry &entry : readMounts()) {
        if (QDir::cleanPath(entry.mountPoint) == path)
            return true;
    }
    return false;
}

bool mountPointIsMounted(const QString &path)
{
    const QString clean = QDir::cleanPath(path);
    for (const MountEntry &entry : readMounts()) {
        if (QDir::cleanPath(entry.mountPoint) == clean)
            return true;
    }
    return false;
}

// Point de montage /mnt/rp_localN d'un chemin de jeu, ou vide.
QString mountPointForPath(const QString &path)
{
    static const QRegularExpression re(QStringLiteral("^(/mnt/rp_local\\d+)(/.*)?$"));
    const QRegularExpressionMatch m = re.match(path.trimmed());
    return m.hasMatch() ? m.captured(1) : QString();
}

struct NetworkTarget {
    QString host;
    int port = 445;
};

NetworkTarget targetFromMountSource(const QString &source)
{
    NetworkTarget target;
    if (source.startsWith(QLatin1String("//"))) {
        const int slash = source.indexOf(QLatin1Char('/'), 2);
        target.host = slash > 2 ? source.mid(2, slash - 2) : source.mid(2);
        target.port = 445;
    } else if (source.contains(QLatin1Char(':'))) {
        target.host = source.section(QLatin1Char(':'), 0, 0);
        target.port = 2049;
    }
    return target;
}

NetworkTarget networkTargetForGame(const WineGame &game)
{
    QString path = game.exePath.trimmed();
    if (path.startsWith(QLatin1String("\\\\")))
        path = uncToUrl(path);
    if (path.contains(QLatin1String("://"))) {
        const QUrl url(path);
        if (url.isValid() && !url.host().isEmpty()) {
            return {url.host(), url.scheme().compare(QLatin1String("nfs"), Qt::CaseInsensitive) == 0
                                   ? 2049 : 445};
        }
    }
    if (path.startsWith(QLatin1String("/mnt/rp_local"))) {
        for (const MountEntry &entry : readMounts()) {
            if (!entry.mountPoint.startsWith(QLatin1String("/mnt/rp_local")))
                continue;
            if (path == entry.mountPoint || path.startsWith(entry.mountPoint + QLatin1Char('/'))) {
                const NetworkTarget target = targetFromMountSource(entry.source);
                if (!target.host.isEmpty())
                    return target;
                break;
            }
        }
    }
    if (!game.networkServer.trimmed().isEmpty()) {
        return {game.networkServer.trimmed(),
                game.networkType.compare(QLatin1String("nfs"), Qt::CaseInsensitive) == 0 ? 2049 : 445};
    }
    return {};
}

// Point de montage /mnt/rp_local… déjà monté pour cette source, ou vide.
QString findExistingMount(const QString &source)
{
    const QString wanted = QDir::cleanPath(source);
    for (const MountEntry &entry : readMounts()) {
        if (!entry.mountPoint.startsWith(QLatin1String("/mnt/rp_local")))
            continue;
        if (QDir::cleanPath(entry.source).compare(wanted, Qt::CaseInsensitive) == 0)
            return entry.mountPoint;
    }
    return {};
}

bool mountHelperAvailable(const QString &kind)
{
    const QString name = kind == QLatin1String("smb") ? QStringLiteral("mount.cifs")
                                                       : QStringLiteral("mount.nfs");
    if (!QStandardPaths::findExecutable(name).isEmpty())
        return true;
    return QFileInfo::exists(QStringLiteral("/sbin/") + name)
           || QFileInfo::exists(QStringLiteral("/usr/sbin/") + name);
}

// Hôtes découverts via Avahi pour un type de service donné (ex. _smb._tcp).
void appendAvahiHostsFromOutput(const QString &output, QStringList &hosts)
{
    for (const QString &line : output.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        if (!line.startsWith(QLatin1Char('=')))
            continue;
        const QStringList fields = line.split(QLatin1Char(';'));
        if (fields.size() < 7)
            continue;
        const QString host = fields.at(6).trimmed();
        if (host.isEmpty() || host == QLatin1String("localhost") || host.startsWith(QLatin1String("127.")))
            continue;
        if (!hosts.contains(host))
            hosts << host;
    }
}

void appendAvahiHosts(const QString &service, QStringList &hosts)
{
    QProcess proc;
    proc.start(QStringLiteral("avahi-browse"),
               {QStringLiteral("-t"), QStringLiteral("-r"), service, QStringLiteral("-p")});
    if (!proc.waitForStarted(3000))
        return;
    if (!proc.waitForFinished(3000)) {
        proc.kill();
        proc.waitForFinished(1000);
    }
    appendAvahiHostsFromOutput(QString::fromLocal8Bit(proc.readAllStandardOutput()), hosts);
}

void appendShare(QVariantList &shares, const QString &type, const QString &share)
{
    const QString cleaned = share.trimmed();
    if (cleaned.isEmpty())
        return;
    for (const QVariant &v : shares) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("type")).toString() == type
            && m.value(QStringLiteral("share")).toString() == cleaned)
            return;
    }
    QVariantMap entry;
    entry.insert(QStringLiteral("label"),
                 (type == QLatin1String("smb") ? QStringLiteral("SMB · ") : QStringLiteral("NFS · "))
                     + cleaned);
    entry.insert(QStringLiteral("share"), cleaned);
    entry.insert(QStringLiteral("type"), type);
    shares.append(entry);
}

void appendSmbSharesFromOutput(const QString &output, QVariantList &shares)
{
    for (const QString &line : output.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        const QStringList fields = line.split(QLatin1Char('|'));
        if (fields.size() < 2 || fields.at(0) != QLatin1String("Disk"))
            continue;
        const QString name = fields.at(1).trimmed();
        if (name.isEmpty() || name.compare(QStringLiteral("IPC$"), Qt::CaseInsensitive) == 0)
            continue;
        appendShare(shares, QStringLiteral("smb"), name);
    }
}

void appendNfsShowmountOutput(const QString &output, QVariantList &shares)
{
    const QStringList lines = output.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (int i = 1; i < lines.size(); ++i) { // la 1re ligne est l'en-tête
        const QString path = lines.at(i).section(QLatin1Char(' '), 0, 0).trimmed();
        if (path.startsWith(QLatin1Char('/')))
            appendShare(shares, QStringLiteral("nfs"), path);
    }
}

void appendNfsAvahiOutput(const QString &output, const QString &host, QVariantList &shares)
{
    for (const QString &line : output.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        if (!line.startsWith(QLatin1Char('=')))
            continue;
        const QStringList fields = line.split(QLatin1Char(';'));
        if (fields.size() < 7 || fields.at(6).trimmed() != host)
            continue;
        QString path;
        if (fields.size() > 9) {
            for (const QString &kv : decodeEscapes(fields.at(9)).split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
                if (kv.startsWith(QLatin1String("path=")))
                    path = kv.mid(5);
            }
        }
        if (path.startsWith(QLatin1Char('/')))
            appendShare(shares, QStringLiteral("nfs"), path);
    }
}

// Échappe une chaîne pour usage entre guillemets simples dans /bin/sh.
QString shellQuote(const QString &value)
{
    QString out = value;
    out.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return QLatin1Char('\'') + out + QLatin1Char('\'');
}

// Étiquette de fichier sway (id de jeu) assainie pour un nom de fichier.
QString swaySafeTag(const QString &tag)
{
    QString safe = tag.trimmed();
    safe.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")), QStringLiteral("_"));
    return safe.isEmpty() ? QStringLiteral("default") : safe;
}

// Supprime les fichiers temporaires créés pour le lancement sway d'un jeu.
void cleanupSwayFiles(const QString &tag)
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dir.isEmpty())
        return;
    const QString safe = swaySafeTag(tag);
    QFile::remove(dir + QStringLiteral("/wml-sway-run-") + safe + QStringLiteral(".sh"));
    QFile::remove(dir + QStringLiteral("/wml-sway-") + safe + QStringLiteral(".conf"));
    QFile::remove(dir + QStringLiteral("/wml-game-ready-") + safe);
}

// Découpe une ligne d'arguments en respectant les guillemets simples/doubles
// et les échappements par antislash (les espaces dans « ... » restent inclus).
QStringList splitArguments(const QString &line)
{
    QStringList out;
    QString current;
    bool inSingle = false;
    bool inDouble = false;
    bool escaped = false;
    bool hasToken = false;
    for (const QChar ch : line) {
        if (escaped) {
            current += ch;
            escaped = false;
            hasToken = true;
            continue;
        }
        if (ch == QLatin1Char('\\') && !inSingle) {
            escaped = true;
            hasToken = true;
            continue;
        }
        if (ch == QLatin1Char('\'') && !inDouble) {
            inSingle = !inSingle;
            hasToken = true;
            continue;
        }
        if (ch == QLatin1Char('"') && !inSingle) {
            inDouble = !inDouble;
            hasToken = true;
            continue;
        }
        if (ch.isSpace() && !inSingle && !inDouble) {
            if (hasToken) {
                out << current;
                current.clear();
                hasToken = false;
            }
            continue;
        }
        current += ch;
        hasToken = true;
    }
    if (hasToken)
        out << current;
    return out;
}

// Vrai si le nom d'un montage gvfs/kio contient « key=value » (valeur exacte).
bool mountNameParamEquals(const QString &name, const QString &key, const QString &value)
{
    const QString needle = key + QLatin1Char('=');
    int from = 0;
    while (true) {
        const int idx = name.indexOf(needle, from, Qt::CaseInsensitive);
        if (idx < 0)
            return false;
        const int start = idx + needle.size();
        int end = name.indexOf(QLatin1Char(','), start);
        if (end < 0)
            end = name.size();
        if (name.mid(start, end - start).compare(value, Qt::CaseInsensitive) == 0)
            return true;
        from = idx + needle.size();
    }
}

bool mountNameHasParam(const QString &name, const QString &key)
{
    return name.contains(key + QLatin1Char('='), Qt::CaseInsensitive);
}

// Hôte présent comme jeton (évite que « pc » corresponde à « pc2 »).
bool mountNameContainsHostToken(const QString &name, const QString &host)
{
    int from = 0;
    while (true) {
        const int idx = name.indexOf(host, from, Qt::CaseInsensitive);
        if (idx < 0)
            return false;
        const bool leftOk = idx == 0 || !name.at(idx - 1).isLetterOrNumber();
        const int end = idx + host.size();
        const bool rightOk = end >= name.size() || !name.at(end).isLetterOrNumber();
        if (leftOk && rightOk)
            return true;
        from = idx + 1;
    }
}

} // namespace

GameManager::GameManager(QObject *parent)
    : QObject(parent)
{
    m_model = new GameModel(this);
    m_defaultWineBinary = m_settings.value(QStringLiteral("defaultWineBinary")).toString();
    m_defaultProtonDir = m_settings.value(QStringLiteral("defaultProtonDir")).toString();
    const QString defaultPrefix =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
        + QStringLiteral("/prefixes");
    m_defaultPrefixDir =
        m_settings.value(QStringLiteral("defaultPrefixDir"), defaultPrefix).toString();
    m_verboseTerminal = m_settings.value(QStringLiteral("verboseTerminal")).toBool();
    m_viewMode = m_settings.value(QStringLiteral("libraryViewMode"),
                                  QStringLiteral("list")).toString();
    if (m_viewMode != QLatin1String("list") && m_viewMode != QLatin1String("medium")
        && m_viewMode != QLatin1String("large"))
        m_viewMode = QStringLiteral("list");
    loadLibrary();
    appendLog(QStringLiteral("Bibliothèque chargée : %1 jeu(x).")
                  .arg(m_model->rowCount()));
    connect(this, &GameManager::networkShareAutoMounted, this,
            &GameManager::handleAutoMountResult);
    m_networkCheckTimer.setInterval(2000);
    connect(&m_networkCheckTimer, &QTimer::timeout, this, &GameManager::checkNetworkAvailability);
    m_networkCheckTimer.start();
}

void GameManager::setDefaultWineBinary(const QString &binary)
{
    if (m_defaultWineBinary == binary)
        return;
    m_defaultWineBinary = binary;
    m_settings.setValue(QStringLiteral("defaultWineBinary"), binary);
    Q_EMIT defaultWineBinaryChanged();
}

void GameManager::setDefaultProtonDir(const QString &dir)
{
    if (m_defaultProtonDir == dir)
        return;
    m_defaultProtonDir = dir;
    m_settings.setValue(QStringLiteral("defaultProtonDir"), dir);
    Q_EMIT defaultProtonDirChanged();
}

void GameManager::setDefaultPrefixDir(const QString &dir)
{
    if (m_defaultPrefixDir == dir)
        return;
    m_defaultPrefixDir = dir;
    m_settings.setValue(QStringLiteral("defaultPrefixDir"), dir);
    Q_EMIT defaultPrefixDirChanged();
}

void GameManager::setVerboseTerminal(bool verbose)
{
    if (m_verboseTerminal == verbose)
        return;
    m_verboseTerminal = verbose;
    m_settings.setValue(QStringLiteral("verboseTerminal"), verbose);
    Q_EMIT verboseTerminalChanged();
    if (verbose)
        appendLog(QStringLiteral("Journal verbose activé — enregistrement dans ") + logFilePath());
}

// Mode d'affichage de la bibliothèque (« list », « medium », « large »),
// mémorisé dans les paramètres.
void GameManager::setViewMode(const QString &mode)
{
    const QString normalized = mode.trimmed();
    if (normalized != QLatin1String("list") && normalized != QLatin1String("medium")
        && normalized != QLatin1String("large"))
        return;
    if (m_viewMode == normalized)
        return;
    m_viewMode = normalized;
    m_settings.setValue(QStringLiteral("libraryViewMode"), normalized);
    Q_EMIT viewModeChanged();
}

QString GameManager::libraryFile() const
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dir);
    return dir + QStringLiteral("/library.json");
}

void GameManager::loadLibrary()
{
    QFile file(libraryFile());
    if (!file.exists())
        return;
    if (!file.open(QIODevice::ReadOnly)) {
        appendLog(QStringLiteral("Impossible de lire la bibliothèque : ") + file.errorString());
        return;
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        const QString backup = libraryFile() + QStringLiteral(".corrupt");
        QFile::remove(backup);
        QFile::copy(libraryFile(), backup);
        appendLog(QStringLiteral("Bibliothèque illisible (") + parseError.errorString()
                  + QStringLiteral(") : sauvegarde dans ") + backup);
        return;
    }
    const QJsonArray games = doc.object().value(QLatin1String("games")).toArray();
    QStringList migrateIcons;
    for (const QJsonValue &value : games) {
        const QJsonObject obj = value.toObject();
        WineGame game;
        game.id = obj.value(QLatin1String("id")).toString();
        if (game.id.isEmpty())
            game.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        game.name = obj.value(QLatin1String("name")).toString();
        game.exePath = obj.value(QLatin1String("exe")).toString();
        game.args = obj.value(QLatin1String("args")).toString();
        game.prefixPath = obj.value(QLatin1String("prefix")).toString();
        game.wineBinary = obj.value(QLatin1String("wine")).toString();
        game.protonDir = obj.value(QLatin1String("proton")).toString();
        game.iconPath = obj.value(QLatin1String("icon")).toString();
        game.mangohud = obj.value(QLatin1String("mangohud")).toBool();
        game.fullscreen = obj.value(QLatin1String("fullscreen")).toBool();
        game.gamepad = obj.value(QLatin1String("gamepad")).toBool();
        game.zink = obj.value(QLatin1String("zink")).toBool();
        game.wayland = obj.value(QLatin1String("wayland")).toBool();
        game.touchMouse = obj.value(QLatin1String("touchMouse")).toBool();
        game.fsr = obj.value(QLatin1String("fsr")).toBool();
        game.maxHeight = obj.value(QLatin1String("maxHeight")).toInt();
        game.vibration = obj.value(QLatin1String("vibration")).toBool();
        game.motionMode = obj.value(QLatin1String("motionMode")).toInt();
        game.motionSensitivity = obj.value(QLatin1String("motionSensitivity")).toDouble(1.0);
        game.fexStats = obj.value(QLatin1String("fexStats")).toBool();
        game.fpsLimit = qBound(0, obj.value(QLatin1String("fpsLimit")).toInt(), 240);
        game.networkFiles = obj.value(QLatin1String("networkFiles")).toBool();
        game.networkServer = obj.value(QLatin1String("networkServer")).toString();
        game.networkShare = obj.value(QLatin1String("networkShare")).toString();
        game.networkType = obj.value(QLatin1String("networkType")).toString();
        game.lastPlayed = static_cast<qint64>(obj.value(QLatin1String("lastPlayed")).toDouble());
        // Migration du cache v2 : les icônes automatiques extraites avant le
        // passage à la grande variante sont re-extraites en arrière-plan après
        // le chargement (sans bloquer le démarrage).
        if (isAutoIconPath(game.iconPath)
            && !game.iconPath.startsWith(iconCacheDir() + QLatin1Char('/')))
            migrateIcons << game.id;
        m_model->addGame(game);
    }
    for (const QString &id : migrateIcons)
        queueIconExtraction(id);
}

// Suit les jeux lancés avec la manette à l'écran : le processus overlay tourne
// tant qu'au moins un de ces jeux est en cours.
void GameManager::setGamepadGame(const QString &gameId, bool active, int rotation,
                                 bool vibration, int motionMode, double motionSensitivity)
{
    const bool wasActive = gamepadActive();
    if (active)
        m_gamepadGames.insert(gameId);
    else
        m_gamepadGames.remove(gameId);

    if (active) {
        // Un seul processus overlay : si un jeu avec des réglages différents
        // démarre (ou si l'overlay tournait déjà), on le remplace proprement.
        if (m_overlayProcess) {
            QProcess *old = m_overlayProcess;
            m_overlayProcess = nullptr;
            old->setProperty("wml_replace", true);
            old->terminate();
        }
        auto *proc = new QProcess(this);
        m_overlayProcess = proc;
        proc->setProperty("wml_replace", false);
        proc->setProcessChannelMode(QProcess::MergedChannels);
        // ce que dit le processus (capteurs et vibreur trouvés, erreurs) va au journal
        auto overlayOutput = std::make_shared<QString>();
        connect(proc, &QProcess::readyRead, this, [this, proc, overlayOutput]() {
            const QString text = QString::fromLocal8Bit(proc->readAll());
            *overlayOutput += text;
            for (const QString &line : text.split(QLatin1Char('\n'), Qt::SkipEmptyParts))
                appendLog(line.trimmed());
        });
        connect(proc, &QProcess::finished, this,
                [this, proc, overlayOutput](int code, QProcess::ExitStatus) {
            const QString output = (*overlayOutput + QString::fromLocal8Bit(proc->readAll())).trimmed();
            const bool replaced = proc->property("wml_replace").toBool();
            proc->deleteLater();
            if (m_overlayProcess == proc)
                m_overlayProcess = nullptr;
            if (replaced)
                return;
            if (code != 0 && !m_gamepadGames.isEmpty()) {
                const QString msg = output.isEmpty()
                    ? QStringLiteral("Manette à l'écran : le processus s'est arrêté (code %1).").arg(code)
                    : output;
                appendLog(msg);
                Q_EMIT gamepadUnavailable(msg);
            }
            if (!m_gamepadGames.isEmpty()) {
                m_gamepadGames.clear();
                Q_EMIT gamepadActiveChanged();
            }
        });
        connect(proc, &QProcess::errorOccurred, this,
                [this, proc, overlayOutput](QProcess::ProcessError error) {
            if (error != QProcess::FailedToStart)
                return;
            proc->deleteLater();
            if (m_overlayProcess == proc)
                m_overlayProcess = nullptr;
            const QString msg = QStringLiteral("Manette à l'écran : impossible de démarrer l'overlay.");
            appendLog(msg);
            Q_EMIT gamepadUnavailable(msg);
            if (!m_gamepadGames.isEmpty()) {
                m_gamepadGames.clear();
                Q_EMIT gamepadActiveChanged();
            }
        });
        QStringList overlayArgs{QStringLiteral("--gamepad-overlay"), QString::number(rotation)};
        if (vibration)
            overlayArgs << QStringLiteral("--vibration");
        if (motionMode > 0)
            overlayArgs << QStringLiteral("--motion") << QString::number(motionMode)
                        << QString::number(motionSensitivity, 'f', 2);
        if (m_gamepadEditOnLaunch) {
            overlayArgs << QStringLiteral("--edit");
            setGamepadEditOnLaunch(false);
        }
        proc->start(QCoreApplication::applicationFilePath(), overlayArgs);
    } else if (m_gamepadGames.isEmpty() && m_overlayProcess) {
        m_gamepadGames.clear();
        m_overlayProcess->terminate();
    }

    if (wasActive != gamepadActive())
        Q_EMIT gamepadActiveChanged();
}

void GameManager::editGamepadLayout()
{
    if (m_editProcess)
        return;
    const QString direction = qEnvironmentVariable("WML_ROTATION", QStringLiteral("right"));
    const int rotation = direction == QLatin1String("left") ? 270
                       : direction == QLatin1String("inverted") ? 180 : 90;
    m_editProcess = new QProcess(this);
    m_editProcess->setProcessChannelMode(QProcess::MergedChannels);
    connect(m_editProcess, &QProcess::finished, this, [this](int, QProcess::ExitStatus) {
        m_editProcess->deleteLater();
        m_editProcess = nullptr;
    });
    connect(m_editProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || !m_editProcess)
            return;
        appendLog(QStringLiteral("Éditeur de manette : impossible de démarrer l'overlay."));
        m_editProcess->deleteLater();
        m_editProcess = nullptr;
    });
    m_editProcess->start(QCoreApplication::applicationFilePath(),
                         {QStringLiteral("--gamepad-overlay"), QString::number(rotation),
                          QStringLiteral("--standalone")});
}

void GameManager::setGamepadEditOnLaunch(bool on)
{
    if (m_gamepadEditOnLaunch == on)
        return;
    m_gamepadEditOnLaunch = on;
    Q_EMIT gamepadEditOnLaunchChanged();
}

void GameManager::saveLibrary()
{
    QJsonArray games;
    const auto &list = m_model->games();
    for (const WineGame &game : list) {
        QJsonObject obj;
        obj.insert(QLatin1String("id"), game.id);
        obj.insert(QLatin1String("name"), game.name);
        obj.insert(QLatin1String("exe"), game.exePath);
        obj.insert(QLatin1String("args"), game.args);
        obj.insert(QLatin1String("prefix"), game.prefixPath);
        obj.insert(QLatin1String("wine"), game.wineBinary);
        obj.insert(QLatin1String("proton"), game.protonDir);
        obj.insert(QLatin1String("icon"), game.iconPath);
        obj.insert(QLatin1String("mangohud"), game.mangohud);
        obj.insert(QLatin1String("fullscreen"), game.fullscreen);
        obj.insert(QLatin1String("gamepad"), game.gamepad);
        obj.insert(QLatin1String("zink"), game.zink);
        obj.insert(QLatin1String("wayland"), game.wayland);
        obj.insert(QLatin1String("touchMouse"), game.touchMouse);
        obj.insert(QLatin1String("fsr"), game.fsr);
        obj.insert(QLatin1String("maxHeight"), game.maxHeight);
        obj.insert(QLatin1String("vibration"), game.vibration);
        obj.insert(QLatin1String("motionMode"), game.motionMode);
        obj.insert(QLatin1String("motionSensitivity"), game.motionSensitivity);
        obj.insert(QLatin1String("fexStats"), game.fexStats);
        obj.insert(QLatin1String("fpsLimit"), game.fpsLimit);
        obj.insert(QLatin1String("networkFiles"), game.networkFiles);
        obj.insert(QLatin1String("networkServer"), game.networkServer);
        obj.insert(QLatin1String("networkShare"), game.networkShare);
        obj.insert(QLatin1String("networkType"), game.networkType);
        obj.insert(QLatin1String("lastPlayed"), double(game.lastPlayed));
        games.append(obj);
    }
    QJsonObject root;
    root.insert(QLatin1String("games"), games);

    QSaveFile file(libraryFile());
    if (!file.open(QIODevice::WriteOnly)) {
        appendLog(QStringLiteral("Impossible d'enregistrer la bibliothèque."));
        return;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!file.commit())
        appendLog(QStringLiteral("Erreur d'écriture de la bibliothèque : ") + file.errorString());
}

namespace {

// Racine d'un dossier GE-Proton/Proton si `info` en désigne un (le dossier
// lui-même, ou son script « proton »), sinon chaîne vide.
QString protonRootFor(const QFileInfo &info)
{
    if (info.isDir()) {
        const QString dir = QDir::cleanPath(info.absoluteFilePath());
        if (QFileInfo(dir + QStringLiteral("/proton")).isFile())
            return dir;
    } else if (info.isFile() && info.fileName() == QLatin1String("proton")) {
        return QDir::cleanPath(info.absolutePath());
    }
    return {};
}

// Dossier bin de Proton : « files/bin » (GE-Proton, Proton récent) ou
// « dist/bin » (anciennes versions).
QString protonBinDir(const QString &root)
{
    for (const char *sub : {"/files/bin", "/dist/bin"}) {
        const QString dir = root + QLatin1String(sub);
        if (QFileInfo(dir).isDir())
            return dir;
    }
    return {};
}

// Architecture (e_machine) d'un binaire ELF, ou -1 si illisible.
int elfMachine(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return -1;
    const QByteArray head = file.read(20);
    if (head.size() < 20 || !head.startsWith("\x7f" "ELF"))
        return -1;
    return static_cast<unsigned char>(head[18])
           | (static_cast<unsigned char>(head[19]) << 8);
}

} // namespace

// Ordre de priorité : GE-Proton du jeu, Wine du jeu, GE-Proton par défaut,
// Wine par défaut, puis « wine » du système.
GameManager::Runner GameManager::resolveRunner(const QString &overrideBinary,
                                               const QString &overrideProton) const
{
    QString firstError;
    const QStringList candidates = {overrideProton, overrideBinary, m_defaultProtonDir,
                                    m_defaultWineBinary, QStringLiteral("wine")};
    for (QString candidate : candidates) {
        candidate = candidate.trimmed();
        if (candidate.isEmpty())
            continue;
        if (candidate == QLatin1String("~") || candidate.startsWith(QLatin1String("~/")))
            candidate = QDir::homePath() + candidate.mid(1);
        // Dossier réseau (smb://, UNC…) : montage automatique et chemin local.
        candidate = resolveNetworkPath(candidate);

        QString path;
        if (QFileInfo(candidate).isAbsolute()) {
            if (!QFileInfo::exists(candidate))
                continue;
            path = candidate;
        } else {
            path = QStandardPaths::findExecutable(candidate);
            if (path.isEmpty())
                continue;
        }
        const QFileInfo info(path);

        // GE-Proton / Proton : dossier racine ou script « proton ».
        const QString root = protonRootFor(info);
        if (!root.isEmpty()) {
            if (protonBinDir(root).isEmpty()) {
                if (firstError.isEmpty())
                    firstError = QStringLiteral("Dossier Proton invalide (files/bin introuvable) : ")
                                 + root;
                continue;
            }
            Runner runner;
            runner.kind = Runner::Kind::Proton;
            runner.root = root;
            runner.program = root + QStringLiteral("/proton");
            return runner;
        }

        if (info.isFile()) {
            Runner runner;
            runner.kind = Runner::Kind::Wine;
            runner.program = path;
            return runner;
        }
        if (firstError.isEmpty())
            firstError = QStringLiteral("Ni binaire Wine ni dossier Proton : ") + candidate;
    }
    Runner none;
    none.error = firstError;
    return none;
}

QString GameManager::runnerWineserver(const Runner &runner) const
{
    if (runner.kind == Runner::Kind::Proton) {
        const QString candidate = protonBinDir(runner.root) + QStringLiteral("/wineserver");
        return QFileInfo::exists(candidate) ? candidate : QString();
    }
    if (runner.kind == Runner::Kind::Wine) {
        // Le wineserver voisin du binaire doit correspondre à sa version
        // (Wine-GE, etc.) ; le wineserver système n'est qu'un repli.
        const QString sibling = QFileInfo(runner.program).absolutePath()
                                + QStringLiteral("/wineserver");
        if (QFileInfo::exists(sibling))
            return sibling;
    }
    return QStandardPaths::findExecutable(QStringLiteral("wineserver"));
}

// Préfixe Wine réel : avec Proton, le dossier choisi est STEAM_COMPAT_DATA_PATH
// et Proton place le préfixe dans « pfx/ ».
QString GameManager::effectiveWinePrefix(const Runner &runner, const QString &prefix) const
{
    return runner.kind == Runner::Kind::Proton ? prefix + QStringLiteral("/pfx") : prefix;
}

QProcessEnvironment GameManager::runnerEnvironment(const Runner &runner,
                                                   const QString &prefix,
                                                   bool fexStats) const
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // Mode verbose : laisser Wine afficher ses canaux err/fixme (diagnostic
    // complet dans le journal et le terminal) ; sinon, sortie silencieuse.
    if (!m_verboseTerminal)
        env.insert(QStringLiteral("WINEDEBUG"), QStringLiteral("-all"));

    if (runner.kind != Runner::Kind::Proton) {
        env.insert(QStringLiteral("WINEPREFIX"), prefix);
        return env;
    }

    env.insert(QStringLiteral("STEAM_COMPAT_DATA_PATH"), prefix);
    if (!env.contains(QStringLiteral("STEAM_COMPAT_CLIENT_INSTALL_PATH"))) {
        // Proton exige cette variable ; sans Steam, un dossier existant suffit.
        QString steam;
        for (const QString &c : {QDir::homePath() + QStringLiteral("/.steam/steam"),
                                 QDir::homePath() + QStringLiteral("/.local/share/Steam")}) {
            if (QFileInfo(c).isDir()) {
                steam = c;
                break;
            }
        }
        env.insert(QStringLiteral("STEAM_COMPAT_CLIENT_INSTALL_PATH"),
                   steam.isEmpty() ? runner.root : steam);
    }
    // Hors Steam : pas d'identifiant de jeu, et on évite les correctifs
    // protonfixes (réseau / base umu) qui n'ont pas de sens ici.
    if (!env.contains(QStringLiteral("SteamGameId")))
        env.insert(QStringLiteral("SteamGameId"), QStringLiteral("0"));
    if (!env.contains(QStringLiteral("SteamAppId")))
        env.insert(QStringLiteral("SteamAppId"), QStringLiteral("0"));
    if (!env.contains(QStringLiteral("PROTONFIXES_DISABLE")))
        env.insert(QStringLiteral("PROTONFIXES_DISABLE"), QStringLiteral("1"));
    // Le Config.json de GE-Proton active ProfileStats : FEX chronomètre alors
    // chaque compilation, chaque verrou de la table de blocs et chaque signal
    // (isb + lecture du compteur), pour des statistiques que seul MangoHud
    // affiche. Mesuré sur Dark Souls III : ~41 fps contre 28-37 avec.
    // Coupé par défaut ; l'option du jeu (fexStats) le rétablit. Une valeur
    // déjà définie par l'utilisateur dans l'environnement reste prioritaire.
    if (!env.contains(QStringLiteral("FEX_PROFILESTATS")))
        env.insert(QStringLiteral("FEX_PROFILESTATS"),
                   fexStats ? QStringLiteral("1") : QStringLiteral("0"));
    return env;
}

// Construit la commande : renvoie le programme à lancer et remplit `arguments`
// (Wine : <payload> ; Proton : python3 proton run <payload>).
QString GameManager::runnerCommand(const Runner &runner, const QStringList &payload,
                                   QStringList &arguments) const
{
    arguments.clear();
    if (runner.kind == Runner::Kind::Proton) {
        const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
        arguments << runner.program << QStringLiteral("run") << payload;
        // Sans python3 dans le PATH, on tente le script directement (shebang).
        if (python.isEmpty()) {
            const QString script = arguments.takeFirst();
            return script;
        }
        return python;
    }
    arguments = payload;
    return runner.program;
}

// Signale un runner x86_64 sur un hôte aarch64 (nécessite alors box64/FEX).
void GameManager::logArchitectureHint(const Runner &runner)
{
    if (runner.kind == Runner::Kind::None
        || QSysInfo::currentCpuArchitecture() != QLatin1String("arm64"))
        return;
    QString probe = runner.program;
    if (runner.kind == Runner::Kind::Proton) {
        const QString bin = protonBinDir(runner.root);
        probe = QFileInfo::exists(bin + QStringLiteral("/wine64"))
                    ? bin + QStringLiteral("/wine64")
                    : bin + QStringLiteral("/wine");
    }
    const int machine = elfMachine(probe);
    if (machine == 62) // EM_X86_64
        appendLog(QStringLiteral("Attention : ") + probe
                  + QStringLiteral(" est un binaire x86_64 sur un hôte aarch64 — il faut "
                                   "box64/FEX, ou une build GE-Proton aarch64."));
}

QString GameManager::defaultPrefixFor(const QString &gameName) const
{
    static const QRegularExpression sanitize(QStringLiteral("[^A-Za-z0-9_.-]"));
    QString name = gameName;
    name.replace(sanitize, QStringLiteral("_"));
    if (name.isEmpty())
        name = QStringLiteral("jeu");
    return m_defaultPrefixDir + QLatin1Char('/') + name;
}

void GameManager::appendLog(const QString &line)
{
    const QString stamped = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"))
             + QStringLiteral("  ") + line;
    m_log += stamped + QStringLiteral("\n");
    if (m_log.size() > 16000)
        m_log = m_log.right(12000);
    Q_EMIT logChanged();
    // Mode verbose : miroir du journal vers stderr — visible en direct quand
    // l'application est lancée depuis un terminal (sortie Wine/Proton, erreurs,
    // cycle de vie des processus).
    if (m_verboseTerminal) {
        std::fprintf(stderr, "%s\n", qPrintable(stamped));
        std::fflush(stderr);
        writeLogFile(line);
    }
}

QString GameManager::logFilePath() const
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
           + QStringLiteral("/wine-mobile-launcher.log");
}

// Mode verbose : le journal est aussi ajouté, avec date complète, à
// « wine-mobile-launcher.log » (dossier de données de l'appli). Rotation simple :
// au-delà de 5 Mo, l'ancien fichier devient « .log.1 ».
void GameManager::writeLogFile(const QString &line)
{
    const QString path = logFilePath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.exists() && file.size() > 5 * 1024 * 1024) {
        QFile::remove(path + QStringLiteral(".1"));
        file.rename(path + QStringLiteral(".1"));
    }
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
        return;
    const QString stamped = QDateTime::currentDateTime().toString(Qt::ISODate)
                            + QStringLiteral("  ") + line + QStringLiteral("\n");
    file.write(stamped.toUtf8());
}

// Sortie d'un processus : une entrée horodatée par ligne (Wine/Proton envoient
// souvent plusieurs lignes d'un coup).
void GameManager::appendProcessOutput(const QString &gameName, const QString &text)
{
    const QStringList lines = text.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &raw : lines) {
        const QString line = raw.trimmed();
        if (!line.isEmpty())
            appendLog(QLatin1Char('[') + gameName + QStringLiteral("] ") + line);
    }
}

void GameManager::clearLog()
{
    m_log.clear();
    Q_EMIT logChanged();
}

// Dossier de cache des icônes extraites. « v2 » : depuis cette version, on
// parcourt toutes les variantes du .ico et on garde la plus grande ; les
// caches « v1 » (…/icons/<id>.png) pouvaient contenir une petite vignette.
QString GameManager::iconCacheDir() const
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
           + QStringLiteral("/icons/v2");
}

// Vrai si le chemin d'icône pointe dans le cache automatique (…/icons/,
// v1 ou v2 — et non vers une image choisie manuellement par l'utilisateur).
bool GameManager::isAutoIconPath(const QString &path) const
{
    return path.startsWith(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                           + QStringLiteral("/icons/"));
}

// Extrait l'icône embarquée d'un exécutable Windows (.exe) avec wrestool
// (paquet icoutils) : les ressources RT_GROUP_ICON sont des .ico, que le
// greffon ICO de Qt sait décoder. Un même .ico contient souvent plusieurs
// variantes (16, 32, 48… 256 px) : on les parcourt toutes et on garde la
// plus grande — sinon le décodeur renvoie une petite vignette par défaut.
QString GameManager::extractExeIcon(const WineGame &game, QString *error)
{
    if (error)
        error->clear();
    const QString exe = resolveNetworkPath(game.exePath);
    // wrestool ne traite que les fichiers PE ; les raccourcis .lnk, scripts
    // .bat et installateurs .msi sont ignorés silencieusement.
    if (exe.isEmpty() || !exe.endsWith(QLatin1String(".exe"), Qt::CaseInsensitive))
        return {};
    const QFileInfo exeInfo(exe);
    if (!exeInfo.isFile()) {
        if (error)
            *error = QStringLiteral("exécutable introuvable");
        return {};
    }
    const QString wrestool = QStandardPaths::findExecutable(QStringLiteral("wrestool"));
    if (wrestool.isEmpty()) {
        if (error)
            *error = QStringLiteral("wrestool introuvable (paquet icoutils)");
        return {};
    }

    QTemporaryDir tempDir;
    if (!tempDir.isValid()) {
        if (error)
            *error = QStringLiteral("dossier temporaire indisponible");
        return {};
    }
    QProcess proc;
    proc.setProgram(wrestool);
    proc.setArguments({QStringLiteral("-x"), QStringLiteral("--type=14"),
                       QStringLiteral("--output"), tempDir.path(),
                       exeInfo.absoluteFilePath()});
    proc.start();
    if (!proc.waitForStarted(3000) || !proc.waitForFinished(10000)) {
        proc.kill();
        proc.waitForFinished(1000);
        if (error)
            *error = QStringLiteral("wrestool n'a pas pu analyser l'exécutable");
        return {};
    }

    const QFileInfoList entries =
        QDir(tempDir.path()).entryInfoList({QStringLiteral("*.ico*")}, QDir::Files);
    QFileInfo best;
    for (const QFileInfo &entry : entries) {
        if (best.filePath().isEmpty() || entry.size() > best.size())
            best = entry;
    }
    if (!best.isFile()) {
        if (error)
            *error = QStringLiteral("aucune ressource d'icône dans l'exécutable");
        return {};
    }
    QImageReader reader(best.absoluteFilePath());
    QImage image;
    const int frames = reader.imageCount();
    if (frames > 1) {
        QImage largest;
        for (int i = 0; i < frames; ++i) {
            if (!reader.jumpToImage(i))
                break;
            const QImage frame = reader.read();
            if (frame.isNull())
                break;
            if (frame.width() * frame.height()
                > largest.width() * largest.height())
                largest = frame;
        }
        image = largest;
    } else {
        image = reader.read();
    }
    if (image.isNull()) {
        if (error)
            *error = QStringLiteral("icône illisible (") + reader.errorString()
                     + QStringLiteral(")");
        return {};
    }
    if (image.width() > 256 || image.height() > 256)
        image = image.scaled(256, 256, Qt::KeepAspectRatio, Qt::SmoothTransformation);

    const QString cache = iconCacheDir();
    if (!QDir().mkpath(cache)) {
        if (error)
            *error = QStringLiteral("cache d'icônes inaccessible");
        return {};
    }
    const QString pngPath = cache + QLatin1Char('/') + game.id + QStringLiteral(".png");
    if (!image.save(pngPath, "PNG")) {
        if (error)
            *error = QStringLiteral("écriture du cache impossible");
        return {};
    }
    appendLog(QStringLiteral("Icône de « ") + game.name + QStringLiteral(" » : variante la plus grande ")
              + QString::number(image.width()) + QStringLiteral("×")
              + QString::number(image.height()) + QStringLiteral(" px."));
    return pngPath;
}

void GameManager::addGame(const QString &name, const QString &exePath, const QString &args,
                          const QString &prefixPath, const QString &wineBinary,
                          const QString &protonDir, const QString &iconPath, bool mangohud,
                          bool fullscreen, bool gamepad, bool zink,
                          bool wayland, bool touchMouse, bool fsr, int maxHeight,
                          bool vibration, int motionMode, double motionSensitivity,
                          bool fexStats, int fpsLimit, bool networkFiles,
                          const QString &networkServer, const QString &networkShare,
                          const QString &networkType)
{
    WineGame game;
    game.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    game.name = name.trimmed();
    game.exePath = exePath.trimmed();
    game.args = args.trimmed();
    game.prefixPath = prefixPath.trimmed();
    game.wineBinary = wineBinary.trimmed();
    game.protonDir = protonDir.trimmed();
    game.iconPath = iconPath.trimmed();
    game.mangohud = mangohud;
    game.fullscreen = fullscreen;
    game.gamepad = gamepad;
    game.zink = zink;
    game.wayland = wayland;
    game.touchMouse = touchMouse;
    game.fsr = fsr;
    game.maxHeight = maxHeight;
    game.vibration = vibration;
    game.motionMode = qBound(0, motionMode, 2);
    game.motionSensitivity = qBound(0.25, motionSensitivity, 4.0);
    game.fexStats = fexStats;
    game.fpsLimit = qBound(0, fpsLimit, 240);
    game.networkFiles = networkFiles;
    game.networkServer = networkServer.trimmed();
    game.networkShare = networkShare.trimmed();
    game.networkType = networkType.trimmed();
    m_model->addGame(game);
    saveLibrary();
    appendLog(QStringLiteral("Jeu ajouté : ") + game.name);
    // Icône extraite en arrière-plan : l'interface reste réactive.
    if (game.iconPath.isEmpty())
        queueIconExtraction(game.id);
}

void GameManager::updateGame(int row, const QString &name, const QString &exePath,
                             const QString &args, const QString &prefixPath,
                             const QString &wineBinary, const QString &protonDir,
                             const QString &iconPath, bool mangohud, bool fullscreen,
                             bool gamepad, bool zink, bool wayland, bool touchMouse, bool fsr, int maxHeight,
                             bool vibration, int motionMode, double motionSensitivity,
                             bool fexStats, int fpsLimit, bool networkFiles,
                             const QString &networkServer, const QString &networkShare,
                             const QString &networkType)
{
    if (row < 0 || row >= m_model->rowCount())
        return;
    WineGame game = m_model->gameAt(row);
    const QString previousExe = game.exePath;
    game.name = name.trimmed();
    game.exePath = exePath.trimmed();
    game.args = args.trimmed();
    game.prefixPath = prefixPath.trimmed();
    game.wineBinary = wineBinary.trimmed();
    game.protonDir = protonDir.trimmed();
    game.iconPath = iconPath.trimmed();
    game.mangohud = mangohud;
    game.fullscreen = fullscreen;
    game.gamepad = gamepad;
    game.zink = zink;
    game.wayland = wayland;
    game.touchMouse = touchMouse;
    game.fsr = fsr;
    game.maxHeight = maxHeight;
    game.vibration = vibration;
    game.motionMode = qBound(0, motionMode, 2);
    game.motionSensitivity = qBound(0.25, motionSensitivity, 4.0);
    game.fexStats = fexStats;
    game.fpsLimit = qBound(0, fpsLimit, 240);
    game.networkFiles = networkFiles;
    game.networkServer = networkServer.trimmed();
    game.networkShare = networkShare.trimmed();
    game.networkType = networkType.trimmed();
    // Icône automatique : extraction si aucune icône n'est définie, ou
    // re-extraction quand l'exécutable a changé et que l'icône actuelle est
    // celle du cache automatique — une image choisie manuellement reste.
    const bool needIcon = game.iconPath.isEmpty()
        || (previousExe != game.exePath && isAutoIconPath(game.iconPath));
    m_model->updateGame(row, game);
    saveLibrary();
    appendLog(QStringLiteral("Jeu mis à jour : ") + game.name);
    if (needIcon)
        queueIconExtraction(game.id);
}

void GameManager::removeGame(int row)
{
    if (row < 0 || row >= m_model->rowCount())
        return;
    const WineGame game = m_model->gameAt(row);
    if (m_processes.contains(game.id)) {
        QProcess *proc = m_processes.value(game.id);
        proc->kill();
        m_processes.remove(game.id);
    }
    m_model->setRunning(game.id, false);
    stopForGame(game);
    // L'icône mise en cache automatiquement ne doit pas survivre au jeu.
    if (isAutoIconPath(game.iconPath))
        QFile::remove(game.iconPath);
    m_model->removeGame(row);
    saveLibrary();
    appendLog(QStringLiteral("Jeu supprimé de la bibliothèque : ") + game.name);
}

void GameManager::launchGame(int row)
{
    if (row < 0 || row >= m_model->rowCount()) {
        Q_EMIT gameLaunched(row, false, QStringLiteral("Index de jeu invalide."));
        return;
    }
    const WineGame game = m_model->gameAt(row);
    if (m_processes.contains(game.id)) {
        appendLog(QStringLiteral("« ") + game.name + QStringLiteral(" » semble déjà lancé."));
        Q_EMIT gameLaunched(row, false, QStringLiteral("Ce jeu est déjà lancé."));
        return;
    }

    const Runner runner = resolveRunner(game.wineBinary, game.protonDir);
    if (runner.kind == Runner::Kind::None) {
        appendLog(runner.error.isEmpty()
                      ? QStringLiteral("Wine introuvable : installez le paquet wine ou définissez ")
                            + QStringLiteral("un binaire Wine ou un dossier GE-Proton dans les paramètres.")
                      : runner.error);
        Q_EMIT gameLaunched(row, false, QStringLiteral("Wine / Proton introuvable."));
        return;
    }
    logArchitectureHint(runner);

    // Serveur réseau confirmé injoignable : inutile de tenter le montage.
    if (game.networkFiles) {
        const NetworkTarget target = networkTargetForGame(game);
        if (!target.host.isEmpty()) {
            const QString key = target.host + QLatin1Char(':') + QString::number(target.port);
            if (m_serverReachable.contains(key) && !m_serverReachable.value(key)) {
                appendLog(QStringLiteral("Dossier réseau non accessible pour « ") + game.name + QStringLiteral(" »."));
                Q_EMIT gameLaunched(row, false, QStringLiteral("Dossier réseau non accessible"));
                return;
            }
        }
    }

    // Jeu sur un partage déjà configuré (/mnt/rp_localN) dont le montage a
    // disparu (redémarrage, démontage) : on le remonte avant de lancer.
    const QString gameMountPoint = mountPointForPath(game.exePath);
    if (game.networkFiles && !gameMountPoint.isEmpty()
        && !mountPointIsMounted(gameMountPoint)
        && !game.networkServer.trimmed().isEmpty()
        && !game.networkShare.trimmed().isEmpty()
        && (game.networkType == QLatin1String("smb") || game.networkType == QLatin1String("nfs"))) {
        if (m_autoMountRunning && m_currentAutoMountJob.gameId == game.id) {
            appendLog(QStringLiteral("Montage automatique de « ") + game.name + QStringLiteral(" » déjà en cours…"));
            return;
        }
        for (const AutoMountJob &job : m_autoMountQueue) {
            if (job.gameId == game.id) {
                appendLog(QStringLiteral("Montage automatique de « ") + game.name + QStringLiteral(" » déjà en attente…"));
                return;
            }
        }
        m_autoMountAttempted.insert((game.networkType + QLatin1Char(':')
                                     + game.networkServer + QLatin1Char(':')
                                     + game.networkShare).trimmed().toLower());
        enqueueAutoMount(game, row);
        return;
    }

    const QString resolvedExe = resolveNetworkPath(game.exePath);
    const QFileInfo exeInfo(resolvedExe);
    if (game.exePath.isEmpty() || !exeInfo.exists() || !exeInfo.isFile()) {
        appendLog(QStringLiteral("Exécutable introuvable : ") + game.exePath
                  + (resolvedExe != game.exePath ? QStringLiteral(" (résolu : ") + resolvedExe + QStringLiteral(")") : QString()));
        const bool networkMissing = game.networkFiles
            && ((!gameMountPoint.isEmpty() && !mountPointIsMounted(gameMountPoint))
                || game.exePath.trimmed().contains(QLatin1String("://"))
                || game.exePath.trimmed().startsWith(QLatin1String("\\\\")));
        Q_EMIT gameLaunched(row, false,
                            networkMissing ? QStringLiteral("Dossier réseau non accessible")
                                           : QStringLiteral("Exécutable introuvable."));
        return;
    }
    if (resolvedExe != game.exePath)
        appendLog(QStringLiteral("Dossier réseau monté : ") + resolvedExe);

    QString prefix = game.prefixPath.trimmed().isEmpty()
        ? defaultPrefixFor(game.name)
        : resolveNetworkPath(game.prefixPath);
    if (!QDir().mkpath(prefix)) {
        Q_EMIT gameLaunched(row, false, QStringLiteral("Impossible de créer le préfixe : ") + prefix);
        return;
    }

    int waylandRotation = 0;
    auto *proc = new QProcess(this);
    {
        QProcessEnvironment gameEnv = runnerEnvironment(runner, prefix, game.fexStats);
        // Limiteur d'images (DXVK : Direct3D 9/10/11). Une valeur déjà définie
        // dans l'environnement de l'utilisateur reste prioritaire.
        if (game.fpsLimit > 0 && !gameEnv.contains(QStringLiteral("DXVK_FRAME_RATE"))) {
            gameEnv.insert(QStringLiteral("DXVK_FRAME_RATE"), QString::number(game.fpsLimit));
            appendLog(QStringLiteral("Limiteur d'images : %1 fps.").arg(game.fpsLimit));
        }
        if (game.zink) {
            // OpenGL (wined3d) traduit en Vulkan par Mesa Zink
            gameEnv.insert(QStringLiteral("MESA_LOADER_DRIVER_OVERRIDE"), QStringLiteral("zink"));
            gameEnv.insert(QStringLiteral("__GLX_VENDOR_LIBRARY_NAME"), QStringLiteral("mesa"));
            gameEnv.insert(QStringLiteral("GALLIUM_DRIVER"), QStringLiteral("zink"));
            appendLog(QStringLiteral("OpenGL via Zink activé."));
        }
        if (game.wayland) {
            // Pilote Wayland de Wine (Proton) : pas de Xwayland, rotation interne
            gameEnv.insert(QStringLiteral("PROTON_ENABLE_WAYLAND"), QStringLiteral("1"));
            if (game.fullscreen) {
                const QString dir = qEnvironmentVariable("WML_ROTATION", QStringLiteral("right"));
                if (dir == QLatin1String("left")) {
                    waylandRotation = 270;
                } else if (dir != QLatin1String("inverted")) {
                    waylandRotation = 90;
                }
                if (waylandRotation)
                    gameEnv.insert(QStringLiteral("WINE_WAYLAND_ROTATE"), QString::number(waylandRotation));
                // Garde les proportions de l'image quand le jeu change de résolution
                gameEnv.insert(QStringLiteral("WINE_WAYLAND_KEEP_ASPECT"), QStringLiteral("1"));
            }
            if (game.touchMouse)
                gameEnv.insert(QStringLiteral("WINE_WAYLAND_TOUCH_MOUSE"), QStringLiteral("1"));
            // Plafond de la résolution que le jeu voit pour l'écran (côté court)
            if (game.maxHeight > 0)
                gameEnv.insert(QStringLiteral("WINE_WAYLAND_MAX_HEIGHT"), QString::number(game.maxHeight));
            // FSR 1 : win32u (patch 0002) force le chemin « fullscreen hack » que Proton coupe en Wayland
            if (game.fsr) {
                gameEnv.insert(QStringLiteral("WINE_FULLSCREEN_FORCE_FSHACK"), QStringLiteral("1"));
                gameEnv.insert(QStringLiteral("WINE_FULLSCREEN_FSR"), QStringLiteral("1"));
            }
            appendLog(QStringLiteral("Pilote Wayland de Wine activé")
                      + (waylandRotation ? QStringLiteral(" (rotation %1°).").arg(waylandRotation) : QStringLiteral(".")));
        }
        proc->setProcessEnvironment(gameEnv);
    }

    QStringList payload{resolvedExe};
    const QStringList extra = splitArguments(game.args);
    if (!extra.isEmpty())
        payload += extra;

    // Plein écran (paysage) : seul le jeu est pivoté, pas l'écran du système.
    // Le jeu tourne dans un sway imbriqué (wlroots, backend Wayland) dont la
    // sortie est tournée de 90° et dont les fenêtres sont en plein écran ;
    // Wine passe par l'Xwayland de sway. La fenêtre de sway est elle-même
    // passée en plein écran par une règle de fenêtre KWin. Sans sway, repli
    // sur un bureau virtuel Wine paysage, sans rotation de l'image.
    QString swayBinary;
    if (game.fullscreen && !game.wayland) {
        swayBinary = QStandardPaths::findExecutable(QStringLiteral("sway"));
        if (!swayBinary.isEmpty()) {
            appendLog(QStringLiteral("Plein écran (paysage) : jeu lancé dans sway imbriqué, sortie pivotée de 90°."));
        } else {
            const QScreen *screen = QGuiApplication::primaryScreen();
            // Pixels PHYSIQUES : Qt rapporte la géométrie logique.
            const qreal dpr = screen ? screen->devicePixelRatio() : 1.0;
            const QRect geom = screen ? screen->geometry() : QRect();
            QSize landscape(1280, 720);
            if (!geom.isEmpty())
                landscape = QSize(qRound(qMax(geom.width(), geom.height()) * dpr),
                                  qRound(qMin(geom.width(), geom.height()) * dpr));
            payload.prepend(QStringLiteral("/desktop=wml,%1x%2")
                                .arg(landscape.width()).arg(landscape.height()));
            payload.prepend(QStringLiteral("explorer"));
            appendLog(QStringLiteral("Plein écran (paysage) : sway introuvable (installez le paquet « sway ») — ")
                      + QStringLiteral("bureau virtuel Wine %1×%2 sans rotation d'image.")
                            .arg(landscape.width()).arg(landscape.height()));
        }
    }

    QStringList arguments;
    const QString wine = runnerCommand(runner, payload, arguments);

    // MangoHud (option par jeu) : le HUD s'insère par LD_PRELOAD devant le
    // binaire Wine/umu-run, comme « mangohud wine jeu.exe ». Si le binaire
    // est absent, on lance quand même le jeu, sans overlay.
    QString hudBinary;
    if (game.mangohud) {
        hudBinary = QStandardPaths::findExecutable(QStringLiteral("mangohud"));
        if (hudBinary.isEmpty())
            appendLog(QStringLiteral("MangoHud introuvable (installez le paquet mangohud) : ")
                      + QStringLiteral("lancement sans overlay."));
    }
    if (hudBinary.isEmpty()) {
        proc->setProgram(wine);
    } else {
        appendLog(QStringLiteral("Overlay MangoHud activé pour « ") + game.name
                  + QStringLiteral(" »."));
        proc->setProgram(hudBinary);
        arguments.prepend(wine);
    }
    bool swayWrapped = false;
    if (!swayBinary.isEmpty()) {
        QString swayError;
        QString swayProgram;
        QStringList swayArguments;
        if (wrapInSway(proc->program(), arguments, swayBinary, game.id,
                       swayProgram, swayArguments, swayError)) {
            proc->setProgram(swayProgram);
            arguments = swayArguments;
            swayWrapped = true;
        } else {
            appendLog(QStringLiteral("Plein écran (paysage) : ") + swayError
                      + QStringLiteral(" — lancement sans rotation."));
        }
    }
    proc->setArguments(arguments);
    proc->setWorkingDirectory(QFileInfo(resolvedExe).absolutePath());

    // Manette à l'écran : processus séparé (overlay layer-shell + manette uinput),
    // démarré avant Wine qui énumère les manettes au lancement.
    if (game.gamepad && game.fullscreen) {
        int rotation = waylandRotation;
        if (swayWrapped) {
            const QString direction = qEnvironmentVariable("WML_ROTATION", QStringLiteral("right"));
            rotation = direction == QLatin1String("left") ? 270
                     : direction == QLatin1String("inverted") ? 180 : 90;
        }
        setGamepadGame(game.id, true, rotation, game.vibration, game.motionMode, game.motionSensitivity);
    }

    // Pas de mise en veille / extinction d'écran pendant le jeu.
    auto inhibit = std::make_shared<IdleInhibit>(
        acquireIdleInhibit(QStringLiteral("Jeu en cours : ") + game.name));
    if (inhibit->hasScreen || inhibit->hasPower)
        appendLog(QStringLiteral("Veille et extinction d'écran suspendues pendant le jeu."));

    auto launchNotified = std::make_shared<bool>(false);
    connect(proc, &QProcess::readyReadStandardOutput, this, [this, game, proc]() {
        appendProcessOutput(game.name, QString::fromLocal8Bit(proc->readAllStandardOutput()));
    });
    connect(proc, &QProcess::readyReadStandardError, this, [this, game, proc]() {
        appendProcessOutput(game.name, QString::fromLocal8Bit(proc->readAllStandardError()));
    });
    connect(proc, &QProcess::started, this, [this, row, launchNotified]() {
        if (*launchNotified)
            return;
        *launchNotified = true;
        Q_EMIT gameLaunched(row, true, {});
    });
    connect(proc, &QProcess::errorOccurred, this,
            [this, row, game, proc, inhibit, launchNotified](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        const bool wasStarted = *launchNotified;
        *launchNotified = true;
        releaseIdleInhibit(*inhibit);
        appendLog(QStringLiteral("Impossible de démarrer « ") + game.name
                  + QStringLiteral(" » : binaire Wine/Proton invalide ?"));
        m_processes.remove(game.id);
        m_model->setRunning(game.id, false);
        setGamepadGame(game.id, false);
        cleanupSwayFiles(game.id);
        proc->deleteLater();
        if (!wasStarted)
            Q_EMIT gameLaunched(row, false, QStringLiteral("Impossible de démarrer le jeu."));
    });
    connect(proc, &QProcess::finished, this,
            [this, game, swayWrapped, inhibit, proc](int exitCode, QProcess::ExitStatus status) {
        releaseIdleInhibit(*inhibit);
        m_processes.remove(game.id);
        m_model->setRunning(game.id, false);
        setGamepadGame(game.id, false);
        // sway fermé (fenêtre fermée, crash) : Wine ne meurt pas avec lui,
        // on arrête donc explicitement le jeu (wineserver -k).
        if (swayWrapped)
            stopForGame(game);
        const QString detail = (status == QProcess::CrashExit)
            ? QStringLiteral("crash")
            : QStringLiteral("code %1").arg(exitCode);
        appendLog(QStringLiteral("« ") + game.name + QStringLiteral(" » terminé (") + detail
                  + QStringLiteral(")."));
        cleanupSwayFiles(game.id);
        proc->deleteLater();
    });

    WineGame updated = game;
    updated.lastPlayed = QDateTime::currentMSecsSinceEpoch();
    m_model->updateGame(row, updated);

    m_processes.insert(game.id, proc);
    m_model->setRunning(game.id, true);
    saveLibrary();
    appendLog(QStringLiteral("Lancement de « ") + game.name + QStringLiteral(" » (préfixe : ")
              + prefix + QStringLiteral(")…"));
    // Plein écran : la fenêtre démarre en mode fenêtré (un plein écran forcé à
    // la création laisse la sortie sway noire). On neutralise d'abord les
    // règles KWin, puis on les active une fois le jeu affiché.
    if (game.fullscreen) {
        ensureFullscreenWindowRules(false);
        const QString marker = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                               + QStringLiteral("/wml-game-ready-") + swaySafeTag(game.id);
        QFile::remove(marker);
        auto *timer = new QTimer(proc);
        timer->setInterval(500);
        int ticks = 0;
        connect(timer, &QTimer::timeout, this, [this, timer, marker, swayWrapped, ticks]() mutable {
            ++ticks;
            // sway : le script crée le marqueur quand une fenêtre du jeu existe ;
            // sans sway : délai fixe de 8 s.
            const bool ready = swayWrapped ? QFile::exists(marker) : ticks >= 16;
            if (ready || ticks >= 180) {
                timer->stop();
                QFile::remove(marker);
                if (ready)
                    applyFullscreenScript();
            }
        });
        timer->start();
    }
    proc->start();
}

// Enveloppe la commande du jeu dans un sway imbriqué dont la sortie est
// tournée (WML_ROTATION = right (90°, défaut) | left (270°) | inverted (180°)).
// Écrit dans le dossier de données de l'appli un script qui lance le jeu puis
// demande à sway de quitter (swaymsg exit), et une config sway minimale :
// Xwayland, sans bordures, toute fenêtre en plein écran. sway se connecte à
// la session Wayland courante (backend Wayland de wlroots).
static bool wrapInSway(const QString &program, const QStringList &args,
                       const QString &swayBinary, const QString &tag,
                       QString &outProgram, QStringList &outArgs, QString &error)
{
    if (QStandardPaths::findExecutable(QStringLiteral("swaymsg")).isEmpty()) {
        error = QStringLiteral("swaymsg introuvable (paquet sway) — lancement sans rotation.");
        return false;
    }
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dir.isEmpty() || !QDir().mkpath(dir)) {
        error = QStringLiteral("dossier de données inaccessible");
        return false;
    }
    const auto quote = [](const QString &s) {
        QString q = s;
        q.replace(QStringLiteral("'"), QStringLiteral("'\\''"));
        return QStringLiteral("'") + q + QStringLiteral("'");
    };
    const QString safeTag = swaySafeTag(tag);
    const QString scriptPath = dir + QStringLiteral("/wml-sway-run-") + safeTag + QStringLiteral(".sh");
    QFile script(scriptPath);
    if (!script.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        error = QStringLiteral("impossible d'écrire ") + scriptPath;
        return false;
    }
    // Le jeu tourne en arrière-plan ; le script surveille les sorties de sway
    // (la fenêtre imbriquée fermée = plus de sortie) et arrête alors le jeu,
    // puis quitte sway. Fin normale du jeu : sway quitte aussi.
    // Avant de lancer le jeu, attendre que la fenêtre sway ait sa taille
    // définitive : KWin la passe en plein écran (règle) après sa création, et
    // un jeu démarré pendant ce redimensionnement reste derrière un écran noir.
    QString body = QStringLiteral(
        "#!/bin/sh\n"
        "prev=''; stable=0; t=0\n"
        "while [ \"$t\" -lt 40 ]; do\n"
        "    cur=$(swaymsg -t get_outputs 2>/dev/null | grep -m1 'Current mode')\n"
        "    if [ -n \"$cur\" ] && [ \"$cur\" = \"$prev\" ]; then stable=$((stable+1)); else stable=0; fi\n"
        "    prev=\"$cur\"\n"
        "    [ \"$stable\" -ge 4 ] && break\n"
        "    t=$((t+1)); sleep 0.5\n"
        "done\n")
        + quote(program);
    for (const QString &a : args)
        body += QStringLiteral(" ") + quote(a);
    body += QStringLiteral(
        " &\n"
        "pid=$!\n"
        "seen=0; zero=0; waited=0; ready=0\n"
        "while kill -0 \"$pid\" 2>/dev/null; do\n"
        "    if [ \"$ready\" = 0 ] && swaymsg -t get_tree 2>/dev/null | grep -q '\"shell\": \"xwayland\"'; then\n"
        "        ready=1; sleep 1; touch %1\n"
        "    fi\n"
        "    n=$(swaymsg -t get_outputs 2>/dev/null | grep -c '\"name\"')\n"
        "    if [ \"$n\" -gt 0 ] 2>/dev/null; then seen=1; zero=0; else zero=$((zero+1)); fi\n"
        "    waited=$((waited+1))\n"
        "    if [ \"$seen\" = 1 ] && [ \"$zero\" -ge 2 ]; then kill \"$pid\" 2>/dev/null; break; fi\n"
        "    if [ \"$seen\" = 0 ] && [ \"$waited\" -ge 20 ]; then kill \"$pid\" 2>/dev/null; break; fi\n"
        "    sleep 1\n"
        "done\n"
        "swaymsg exit >/dev/null 2>&1\n")
                .arg(quote(dir + QStringLiteral("/wml-game-ready-") + safeTag));
    script.write(body.toUtf8());
    script.close();
    script.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                          | QFileDevice::ExeOwner);

    const QString direction = qEnvironmentVariable("WML_ROTATION", QStringLiteral("right"));
    const QString transform = direction == QLatin1String("left") ? QStringLiteral("270")
                            : direction == QLatin1String("inverted") ? QStringLiteral("180")
                            : QStringLiteral("90");
    const QString confPath = dir + QStringLiteral("/wml-sway-") + safeTag + QStringLiteral(".conf");
    QFile conf(confPath);
    if (!conf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        error = QStringLiteral("impossible d'écrire ") + confPath;
        QFile::remove(scriptPath);
        return false;
    }
    conf.write(QStringLiteral("xwayland enable\n"
                              "default_border none\n"
                              "output * scale 1\n"
                              "output * transform %1\n"
                              "for_window [shell=\".*\"] fullscreen enable\n"
                              "exec %2\n").arg(transform, quote(scriptPath)).toUtf8());
    conf.close();

    outProgram = swayBinary;
    outArgs = {QStringLiteral("-c"), confPath};
    return true;
}

// Plein écran : charge dans KWin (D-Bus, org.kde.kwin.Scripting) un petit
// script qui met en plein écran la fenêtre sway (« wlroots ») ou le bureau
// virtuel Wine (« wml »), puis le décharge. Pas de règle persistante.
void GameManager::applyFullscreenScript()
{
    QString qdbus = QStandardPaths::findExecutable(QStringLiteral("qdbus6"));
    if (qdbus.isEmpty())
        qdbus = QStandardPaths::findExecutable(QStringLiteral("qdbus-qt6"));
    if (qdbus.isEmpty())
        qdbus = QStandardPaths::findExecutable(QStringLiteral("qdbus"));
    if (qdbus.isEmpty()) {
        appendLog(QStringLiteral("Plein écran : qdbus6 introuvable (paquet qt6-tools)."));
        return;
    }
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dir);
    const QString path = dir + QStringLiteral("/wml-fullscreen.js");
    QFile js(path);
    if (!js.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        appendLog(QStringLiteral("Plein écran : impossible d'écrire ") + path);
        return;
    }
    js.write("var list = (typeof workspace.windowList === 'function') ? workspace.windowList() : workspace.clientList();\n"
             "for (var i = 0; i < list.length; ++i) {\n"
             "    var w = list[i];\n"
             "    var cls = String(w.resourceClass || w.resourceName || '');\n"
             "    var cap = String(w.caption || '');\n"
             "    if (cls.indexOf('wlroots') >= 0 || cap.indexOf('wlroots') >= 0 || cap.indexOf('wml - Wine') === 0)\n"
             "        w.fullScreen = true;\n"
             "}\n");
    js.close();

    // Appels qdbus exécutés en arrière-plan : l'interface ne se fige pas.
    const QString q = shellQuote(qdbus);
    const QString name = QStringLiteral("wml-fullscreen");
    const QString script = q + QStringLiteral(" org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript ") + name
        + QStringLiteral(" >/dev/null 2>&1\n")
        + QStringLiteral("id=(") + q + QStringLiteral(" org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript ")
        + shellQuote(path) + QLatin1Char(' ') + name + QStringLiteral(")\n")
        + QStringLiteral("if [ -n \"$id\" ] && [ \"$id\" != \"-1\" ]; then\n")
        + QStringLiteral("  ") + q + QStringLiteral(" org.kde.KWin \"/Scripting/Script$id\" org.kde.kwin.Script.run\n")
        + QStringLiteral("  ") + q + QStringLiteral(" org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript ")
        + name + QStringLiteral("\nfi\n");
    QProcess::startDetached(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), script});
    appendLog(QStringLiteral("Plein écran : demandé à KWin (script)."));
}

// Plein écran : installe (idempotent) des règles de fenêtre KWin qui forcent
// le plein écran de la fenêtre imbriquée de sway (classe « wlroots ») et du
// bureau virtuel Wine de repli (titre « wml »). KWin applique lui-même la règle dès que
// la fenêtre apparaît : ni script, ni minuteur, ni pid. L'orientation du
// système n'est jamais modifiée.
void GameManager::ensureFullscreenWindowRules(bool enable)
{
    QString writer = QStandardPaths::findExecutable(QStringLiteral("kwriteconfig6"));
    QString reader = QStandardPaths::findExecutable(QStringLiteral("kreadconfig6"));
    if (writer.isEmpty() || reader.isEmpty()) {
        writer = QStandardPaths::findExecutable(QStringLiteral("kwriteconfig5"));
        reader = QStandardPaths::findExecutable(QStringLiteral("kreadconfig5"));
    }
    if (writer.isEmpty() || reader.isEmpty()) {
        appendLog(QStringLiteral("Plein écran : kwriteconfig introuvable (paquet kconfig) — ")
                  + QStringLiteral("règle KWin non installée, passez la fenêtre en plein écran à la main."));
        return;
    }

    struct Rule { QString id, description, key, value; };
    const QList<Rule> rules = {
        // Fenêtre imbriquée de sway : classe « wlroots » (backend Wayland).
        {QStringLiteral("wml-fullscreen-sway"),
         QStringLiteral("Wine Mobile Launcher : plein écran (sway)"),
         QStringLiteral("wmclass"), QStringLiteral("wlroots")},
        // Même fenêtre de sway, par son titre (« wlroots - WL-1 ») au cas où la
        // classe ne serait pas celle attendue.
        {QStringLiteral("wml-fullscreen-sway-title"),
         QStringLiteral("Wine Mobile Launcher : plein écran (sway, titre)"),
         QStringLiteral("title"), QStringLiteral("wlroots")},
        // Bureau virtuel Wine (repli sans sway) : titre « wml - Wine desktop ».
        {QStringLiteral("wml-fullscreen-desktop"),
         QStringLiteral("Wine Mobile Launcher : plein écran (bureau virtuel Wine)"),
         QStringLiteral("title"), QStringLiteral("wml")},
    };

    // Un seul script shell (au lieu de ~15 processus bloquants successifs) :
    // lecture des règles existantes, ajout/mise à jour des nôtres, conservation
    // de l'ordre de l'utilisateur. KWin relit ensuite ses règles via D-Bus.
    QStringList writeLines;
    for (const Rule &r : rules) {
        writeLines << QStringLiteral("w %1 Description %2").arg(shellQuote(r.id), shellQuote(r.description));
        writeLines << QStringLiteral("w %1 %2 %3").arg(shellQuote(r.id), shellQuote(r.key), shellQuote(r.value));
        writeLines << QStringLiteral("w %1 %2 2").arg(shellQuote(r.id), shellQuote(r.key + QStringLiteral("match")));
        if (r.key == QLatin1String("wmclass"))
            writeLines << QStringLiteral("w %1 wmclasscomplete false").arg(shellQuote(r.id));
        writeLines << QStringLiteral("w %1 fullscreen true").arg(shellQuote(r.id));
        writeLines << QStringLiteral("w %1 fullscreenrule %2")
                          .arg(shellQuote(r.id), enable ? QStringLiteral("2") : QStringLiteral("1"));
    }
    const QStringList ids = {rules.at(0).id, rules.at(1).id, rules.at(2).id};
    const QString script = QStringLiteral(
        "writer=%1; reader=%2\n"
        "order=$(\"$reader\" --file kwinrulesrc --group General --key Order 2>/dev/null)\n"
        "oldrules=$(\"$reader\" --file kwinrulesrc --group General --key rules 2>/dev/null)\n"
        "ids=\"$order\"\n"
        "add() { case \",$ids,\" in *\",$1,\"*) ;; *) ids=\"${ids:+$ids,}$1\";; esac; }\n"
        "oldIFS=$IFS; IFS=,; for id in $oldrules; do [ -n \"$id\" ] && add \"$id\"; done; IFS=$oldIFS\n"
        "add %3; add %4; add %5\n"
        "w() { \"$writer\" --file kwinrulesrc --group \"$1\" --key \"$2\" \"$3\"; }\n"
        "%6\n"
        "w General Order \"$ids\"\n"
        "w General rules \"$ids\"\n"
        "count=0; oldIFS=$IFS; IFS=,; for id in $ids; do [ -n \"$id\" ] && count=$((count+1)); done; IFS=$oldIFS\n"
        "w General count \"$count\"\n")
        .arg(shellQuote(writer), shellQuote(reader), shellQuote(ids.at(0)), shellQuote(ids.at(1)),
             shellQuote(ids.at(2)), writeLines.join(QLatin1Char('\n')));

    QProcess proc;
    proc.start(QStringLiteral("/bin/sh"), {QStringLiteral("-c"), script});
    if (!proc.waitForStarted(1000) || !proc.waitForFinished(2500)) {
        if (proc.state() != QProcess::NotRunning) {
            proc.kill();
            proc.waitForFinished(200);
        }
        appendLog(QStringLiteral("Plein écran : écriture des règles KWin trop lente ou impossible."));
        return;
    }

    // KWin relit ses règles (sans attendre la réponse).
    const QDBusMessage msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.KWin"), QStringLiteral("/KWin"),
        QStringLiteral("org.kde.KWin"), QStringLiteral("reconfigure"));
    QDBusConnection::sessionBus().asyncCall(msg);
    if (enable)
        appendLog(QStringLiteral("Plein écran : règle de fenêtre KWin activée (jeu affiché)."));
}

void GameManager::stopForGame(const WineGame &game)
{
    const Runner runner = resolveRunner(game.wineBinary, game.protonDir);
    const QString server = runnerWineserver(runner);
    if (server.isEmpty()) {
        appendLog(QStringLiteral("wineserver introuvable, impossible d'arrêter « ")
                  + game.name + QStringLiteral(" »."));
        return;
    }

    const QString prefix = game.prefixPath.trimmed().isEmpty()
        ? defaultPrefixFor(game.name)
        : resolveNetworkPath(game.prefixPath);
    auto *proc = new QProcess(this);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("WINEPREFIX"), effectiveWinePrefix(runner, prefix));
    if (runner.kind == Runner::Kind::Proton) {
        // Le wineserver de Proton charge ses bibliothèques depuis son dossier.
        QStringList libs;
        for (const char *sub : {"/files/lib64", "/files/lib", "/dist/lib64", "/dist/lib"}) {
            const QString dir = runner.root + QLatin1String(sub);
            if (QFileInfo(dir).isDir())
                libs << dir;
        }
        const QString old = env.value(QStringLiteral("LD_LIBRARY_PATH"));
        if (!old.isEmpty())
            libs << old;
        if (!libs.isEmpty())
            env.insert(QStringLiteral("LD_LIBRARY_PATH"), libs.join(QLatin1Char(':')));
    }
    proc->setProcessEnvironment(env);
    proc->setProgram(server);
    proc->setArguments({QStringLiteral("-k")});
    connect(proc, &QProcess::finished, this, [this, game]() {
        appendLog(QStringLiteral("Arrêt demandé pour « ") + game.name
                  + QStringLiteral(" » (wineserver -k)."));
    });
    connect(proc, &QProcess::finished, proc, &QObject::deleteLater);
    proc->start();
}

void GameManager::stopGame(int row)
{
    if (row < 0 || row >= m_model->rowCount())
        return;
    stopForGame(m_model->gameAt(row));
}

// Action explicite de l'interface : re-extraction forcée de l'icône depuis
// l'exécutable (remplace une image choisie manuellement ou un cache périmé).
void GameManager::refreshIcon(int row)
{
    if (row < 0 || row >= m_model->rowCount())
        return;
    queueIconExtraction(m_model->gameAt(row).id, true);
}

int GameManager::findGameRow(const QString &gameId) const
{
    if (!m_model)
        return -1;
    const auto &list = m_model->games();
    for (int i = 0; i < list.size(); ++i) {
        if (list.at(i).id == gameId)
            return i;
    }
    return -1;
}

// Extraction d'icône asynchrone : wrestool tourne dans un QProcess, puis l'ICO
// est décodé et enregistré dans le cache ; le jeu est mis à jour par son id.
// Aucun appel bloquant (gio/réseau) : seuls les chemins locaux déjà accessibles
// (y compris /mnt/rp_localN monté) sont traités ici.
void GameManager::queueIconExtraction(const QString &gameId, bool force)
{
    const int row = findGameRow(gameId);
    if (row < 0)
        return;
    const WineGame game = m_model->gameAt(row);
    const QString exePath = game.exePath.trimmed();
    if (exePath.isEmpty() || !exePath.endsWith(QLatin1String(".exe"), Qt::CaseInsensitive))
        return;
    if (exePath.contains(QLatin1String("://")) || exePath.startsWith(QLatin1String("\\\\"))) {
        appendLog(QStringLiteral("Pas d'icône pour « ") + game.name
                  + QStringLiteral(" » (chemin réseau non monté)."));
        return;
    }
    const QFileInfo exeInfo(exePath);
    if (!exeInfo.isFile()) {
        appendLog(QStringLiteral("Pas d'icône pour « ") + game.name
                  + QStringLiteral(" » (exécutable introuvable)."));
        return;
    }
    const QString wrestool = QStandardPaths::findExecutable(QStringLiteral("wrestool"));
    if (wrestool.isEmpty()) {
        appendLog(QStringLiteral("Pas d'icône pour « ") + game.name
                  + QStringLiteral(" » (wrestool introuvable, paquet icoutils)."));
        return;
    }
    // Une seule extraction à la fois par jeu : la précédente est annulée.
    if (QProcess *old = m_iconProcesses.value(gameId)) {
        if (old->state() != QProcess::NotRunning)
            old->kill();
    }
    const quint64 token = ++m_iconTokens[gameId];
    auto tempDir = std::make_shared<QTemporaryDir>();
    if (!tempDir->isValid()) {
        appendLog(QStringLiteral("Pas d'icône pour « ") + game.name
                  + QStringLiteral(" » (dossier temporaire indisponible)."));
        return;
    }
    auto *proc = new QProcess(this);
    m_iconProcesses.insert(gameId, proc);
    proc->setProgram(wrestool);
    proc->setArguments({QStringLiteral("-x"), QStringLiteral("--type=14"),
                        QStringLiteral("--output"), tempDir->path(),
                        exeInfo.absoluteFilePath()});
    connect(proc, &QProcess::finished, this,
            [this, proc, tempDir, gameId, force, token, exePath](int exitCode, QProcess::ExitStatus status) {
                proc->deleteLater();
                if (m_iconProcesses.value(gameId) == proc)
                    m_iconProcesses.remove(gameId);
                if (m_iconTokens.value(gameId) != token)
                    return;
                const int r = findGameRow(gameId);
                if (r < 0)
                    return;
                WineGame g = m_model->gameAt(r);
                if (!force && !(g.iconPath.isEmpty() || isAutoIconPath(g.iconPath)))
                    return;
                if (g.exePath.trimmed() != exePath)
                    return;
                const QFileInfoList entries =
                    QDir(tempDir->path()).entryInfoList({QStringLiteral("*.ico*")}, QDir::Files);
                QFileInfo best;
                for (const QFileInfo &entry : entries) {
                    if (best.filePath().isEmpty() || entry.size() > best.size())
                        best = entry;
                }
                if (status != QProcess::NormalExit || exitCode != 0 || !best.isFile()) {
                    appendLog(QStringLiteral("Pas d'icône pour « ") + g.name
                              + QStringLiteral(" » (aucune ressource d'icône extraite)."));
                    return;
                }
                QImageReader reader(best.absoluteFilePath());
                QImage image;
                const int frames = reader.imageCount();
                if (frames > 1) {
                    QImage largest;
                    for (int i = 0; i < frames; ++i) {
                        if (!reader.jumpToImage(i))
                            break;
                        const QImage frame = reader.read();
                        if (frame.isNull())
                            break;
                        if (frame.width() * frame.height() > largest.width() * largest.height())
                            largest = frame;
                    }
                    image = largest;
                } else {
                    image = reader.read();
                }
                if (image.isNull()) {
                    appendLog(QStringLiteral("Pas d'icône pour « ") + g.name
                              + QStringLiteral(" » (icône illisible)."));
                    return;
                }
                if (image.width() > 256 || image.height() > 256)
                    image = image.scaled(256, 256, Qt::KeepAspectRatio, Qt::SmoothTransformation);
                const QString cache = iconCacheDir();
                if (!QDir().mkpath(cache)) {
                    appendLog(QStringLiteral("Pas d'icône pour « ") + g.name
                              + QStringLiteral(" » (cache d'icônes inaccessible)."));
                    return;
                }
                const QString pngPath = cache + QLatin1Char('/') + g.id + QStringLiteral(".png");
                if (!image.save(pngPath, "PNG")) {
                    appendLog(QStringLiteral("Pas d'icône pour « ") + g.name
                              + QStringLiteral(" » (écriture du cache impossible)."));
                    return;
                }
                const QString oldIcon = g.iconPath;
                g.iconPath = pngPath;
                m_model->updateGame(r, g);
                if (isAutoIconPath(oldIcon) && oldIcon != pngPath)
                    QFile::remove(oldIcon);
                saveLibrary();
                appendLog(QStringLiteral("Icône extraite de l'exécutable pour « ")
                          + g.name + QStringLiteral(" »."));
            });
    connect(proc, &QProcess::errorOccurred, this,
            [this, proc, gameId](QProcess::ProcessError error) {
                if (error != QProcess::FailedToStart)
                    return;
                proc->deleteLater();
                if (m_iconProcesses.value(gameId) == proc)
                    m_iconProcesses.remove(gameId);
                const int r = findGameRow(gameId);
                if (r >= 0)
                    appendLog(QStringLiteral("Pas d'icône pour « ")
                              + m_model->gameAt(r).name
                              + QStringLiteral(" » (wrestool n'a pas pu démarrer)."));
            });
    proc->start();
}

void GameManager::createPrefix(const QString &prefixPath)
{
    const QString path = resolveNetworkPath(QDir::fromNativeSeparators(prefixPath.trimmed()));
    if (path.isEmpty()) {
        Q_EMIT prefixCreationFinished(path, false, QStringLiteral("Chemin du préfixe vide."));
        return;
    }
    const Runner runner = resolveRunner({});
    if (runner.kind == Runner::Kind::None) {
        Q_EMIT prefixCreationFinished(path, false,
                                      runner.error.isEmpty()
                                          ? QStringLiteral("Wine / Proton introuvable.")
                                          : runner.error);
        return;
    }
    logArchitectureHint(runner);
    if (!QDir().mkpath(path)) {
        Q_EMIT prefixCreationFinished(path, false,
                                      QStringLiteral("Impossible de créer le dossier : ") + path);
        return;
    }

    auto *proc = new QProcess(this);
    proc->setProcessEnvironment(runnerEnvironment(runner, path));
    QStringList bootArgs;
    proc->setProgram(runnerCommand(
        runner, {QStringLiteral("wineboot"), QStringLiteral("-i")}, bootArgs));
    proc->setArguments(bootArgs);
    connect(proc, &QProcess::finished, this,
            [this, proc, path](int exitCode, QProcess::ExitStatus status) {
                proc->deleteLater();
                const bool ok = (status == QProcess::NormalExit && exitCode == 0);
                if (ok)
                    appendLog(QStringLiteral("Préfixe créé : ") + path);
                else
                    appendLog(QStringLiteral("Échec de création du préfixe ") + path
                              + QStringLiteral(" (code %1).").arg(exitCode));
                Q_EMIT prefixCreationFinished(path, ok,
                                              ok ? QStringLiteral("Préfixe Wine créé avec succès.")
                                                 : QStringLiteral("Échec de création (code %1).")
                                                       .arg(exitCode));
            });
    connect(proc, &QProcess::errorOccurred, this, [this, proc, path](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        proc->deleteLater();
        appendLog(QStringLiteral("Impossible de lancer wineboot pour ") + path);
        Q_EMIT prefixCreationFinished(path, false,
                                      QStringLiteral("Impossible de lancer wineboot."));
    });
    appendLog(QStringLiteral("Création du préfixe « ") + path
              + QStringLiteral(" » (wineboot -i)…"));
    proc->start();
}

QString GameManager::detectWine(const QString &overrideBinary,
                                const QString &overrideProton) const
{
    const Runner runner = resolveRunner(overrideBinary, overrideProton);
    switch (runner.kind) {
    case Runner::Kind::Wine:
        return runner.program;
    case Runner::Kind::Proton:
        return runner.root + QStringLiteral(" (Proton)");
    case Runner::Kind::None:
        break;
    }
    return {};
}

QString GameManager::urlToPath(const QUrl &url) const
{
    return url.isLocalFile() ? url.toLocalFile() : url.toString();
}

bool GameManager::networkPathAvailable(const QString &path) const
{
    QString input = path.trimmed();
    if (input.isEmpty())
        return false;
    if (input.startsWith(QLatin1String("\\\\")))
        input = uncToUrl(input);

    // Chemin local : s'il est sous /mnt/rp_localN, le point de montage doit être
    // réellement monté (sinon le dossier vide existe toujours).
    if (!input.contains(QLatin1String("://"))) {
        static const QRegularExpression localRe(QStringLiteral("^(/mnt/rp_local\\d+)(/.*)?$"));
        const QRegularExpressionMatch m = localRe.match(input);
        if (m.hasMatch()) {
            bool mounted = false;
            for (const MountEntry &entry : readMounts()) {
                if (QDir::cleanPath(entry.mountPoint) == QDir::cleanPath(m.captured(1))) {
                    mounted = true;
                    break;
                }
            }
            if (!mounted)
                return false;
            // Ne pas stat le montage réseau (peut bloquer si le serveur ne répond
            // plus) : sa présence dans /proc/mounts suffit.
            return true;
        }
        return QFileInfo::exists(input);
    }

    const QUrl url(input);
    if (!url.isValid() || url.scheme().isEmpty() || url.isLocalFile())
        return false;
    const QString host = url.host();
    const QStringList segs = url.path().split(QLatin1Char('/'), Qt::SkipEmptyParts);
    const QString share = segs.isEmpty() ? QString() : segs.first();
    const bool isSmb = url.scheme().compare(QLatin1String("smb"), Qt::CaseInsensitive) == 0;

    // Montages /mnt/rp_localN : comparer la source à l'hôte/partage.
    for (const MountEntry &entry : readMounts()) {
        if (!entry.mountPoint.startsWith(QLatin1String("/mnt/rp_local")))
            continue;
        const QString source = entry.source;
        if (isSmb) {
            if (host.isEmpty() || share.isEmpty())
                continue;
            if (source.compare(QStringLiteral("//") + host + QLatin1Char('/') + share,
                               Qt::CaseInsensitive) != 0)
                continue;
            return true;
        } else if (url.scheme().compare(QLatin1String("nfs"), Qt::CaseInsensitive) == 0) {
            // Source montée : « hôte:/export » ; l'URL contient l'export + le
            // chemin du fichier. On compare donc l'hôte et un préfixe d'export.
            const int colon = source.indexOf(QLatin1Char(':'));
            if (colon <= 0)
                continue;
            if (source.left(colon).compare(host, Qt::CaseInsensitive) != 0)
                continue;
            QString exportPath = source.mid(colon + 1);
            while (exportPath.size() > 1 && exportPath.endsWith(QLatin1Char('/')))
                exportPath.chop(1);
            const QString urlPath = url.path();
            if (exportPath == QLatin1String("/") || urlPath == exportPath
                || urlPath.startsWith(exportPath + QLatin1Char('/')))
                return true;
        }
    }

    // Montages utilisateur (gvfs, kio-fuse) : vérifier les paramètres
    // server=/share= exacts avant de considérer le partage disponible, sans
    // stat réseau bloquant.
    for (const QString &root : networkMountRoots()) {
        QDir rootDir(root);
        if (!rootDir.exists())
            continue;
        const QFileInfoList mounts = rootDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo &mi : mounts) {
            const QString name = mi.fileName();
            if (mountNameHasParam(name, QStringLiteral("server"))) {
                if (!mountNameParamEquals(name, QStringLiteral("server"), host))
                    continue;
            } else if (!mountNameContainsHostToken(name, host)) {
                continue;
            }
            if (isSmb && !share.isEmpty()) {
                if (mountNameHasParam(name, QStringLiteral("share"))) {
                    if (!mountNameParamEquals(name, QStringLiteral("share"), share))
                        continue;
                } else {
                    continue;
                }
            }
            if (mi.exists())
                return true;
        }
    }
    return false;
}

// Sonde TCP non bloquante : détecte un serveur débranché même si le montage
// CIFS/NFS reste présent dans /proc/mounts (stat sur un montage mort peut
// bloquer le noyau, on ne sonde donc que la connexion TCP).
void GameManager::probeServer(const QString &host, int port)
{
    if (host.isEmpty())
        return;
    const QString key = host + QLatin1Char(':') + QString::number(port);
    if (m_probingServers.contains(key))
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - m_serverLastProbe.value(key, 0) < 1500)
        return;
    m_probingServers.insert(key);
    m_serverLastProbe.insert(key, now);

    auto *sock = new QTcpSocket(this);
    auto finished = std::make_shared<bool>(false);
    auto finish = [this, sock, key, host, finished](bool ok) {
        if (*finished)
            return;
        *finished = true;
        sock->deleteLater();
        m_probingServers.remove(key);
        const bool had = m_serverReachable.contains(key);
        const bool previous = m_serverReachable.value(key, true);
        m_serverReachable.insert(key, ok);
        if (!had || previous != ok) {
            appendLog(QStringLiteral("Serveur réseau %1 %2.")
                          .arg(host, ok ? QStringLiteral("joignable") : QStringLiteral("injoignable")));
            QTimer::singleShot(0, this, [this]() { checkNetworkAvailability(); });
        }
    };
    connect(sock, &QTcpSocket::connected, this, [sock, finish]() {
        finish(true);
        sock->abort();
    });
    connect(sock, &QTcpSocket::errorOccurred, this,
            [finish](QAbstractSocket::SocketError) { finish(false); });
    QTimer::singleShot(1200, sock, [sock, finish]() {
        if (sock->state() != QAbstractSocket::UnconnectedState) {
            sock->abort();
            finish(false);
        }
    });
    sock->connectToHost(host, port);
}

void GameManager::checkNetworkAvailability()
{
    if (!m_model)
        return;
    const int count = m_model->rowCount();
    for (int i = 0; i < count; ++i) {
        const WineGame game = m_model->gameAt(i);
        bool available = true;
        if (game.networkFiles) {
            const NetworkTarget target = networkTargetForGame(game);
            const QString portKey = target.host + QLatin1Char(':') + QString::number(target.port);
            if (!target.host.isEmpty()) {
                probeServer(target.host, target.port);
                if (m_serverReachable.contains(portKey) && !m_serverReachable.value(portKey))
                    available = false;
                else
                    available = networkPathAvailable(game.exePath);
            } else {
                available = networkPathAvailable(game.exePath);
            }
            // Remontage automatique des partages déjà configurés dès que le
            // serveur est confirmé joignable (une seule tentative par session
            // pour ne pas redemander un mot de passe en boucle).
            const QString mp = mountPointForPath(game.exePath);
            if (!mp.isEmpty() && !mountPointIsMounted(mp)
                && m_serverReachable.value(portKey, false)
                && !game.networkServer.trimmed().isEmpty()
                && !game.networkShare.trimmed().isEmpty()
                && (game.networkType == QLatin1String("smb") || game.networkType == QLatin1String("nfs"))) {
                const QString spec = game.networkType == QLatin1String("smb")
                    ? QStringLiteral("//") + game.networkServer + QLatin1Char('/') + game.networkShare
                    : game.networkServer + QLatin1Char(':') + game.networkShare;
                const QString specKey = spec.toLower();
                if (!m_autoMountAttempted.contains(specKey)
                    && !m_pendingMountSources.contains(specKey)) {
                    m_autoMountAttempted.insert(specKey);
                    enqueueAutoMount(game);
                }
            }
        }
        m_model->setNetworkAvailable(i, available);
    }
}

void GameManager::enqueueAutoMount(const WineGame &game, int launchRow)
{
    const QString mp = mountPointForPath(game.exePath);
    const QString type = game.networkType.trimmed().toLower();
    if (mp.isEmpty() || (type != QLatin1String("smb") && type != QLatin1String("nfs"))
        || game.networkServer.trimmed().isEmpty() || game.networkShare.trimmed().isEmpty())
        return;
    AutoMountJob job;
    job.server = game.networkServer.trimmed();
    job.share = game.networkShare.trimmed();
    job.type = type;
    job.mountPoint = mp;
    job.gameId = game.id;
    job.launchRow = launchRow;

    if (m_autoMountRunning && m_currentAutoMountJob.server == job.server
        && m_currentAutoMountJob.share == job.share
        && m_currentAutoMountJob.gameId == job.gameId) {
        if (launchRow >= 0)
            m_currentAutoMountJob.launchRow = launchRow;
        return;
    }
    for (AutoMountJob &queued : m_autoMountQueue) {
        if (queued.gameId == job.gameId) {
            if (launchRow >= 0)
                queued.launchRow = launchRow;
            return;
        }
    }
    m_autoMountQueue.append(job);
    processAutoMountQueue();
}

void GameManager::processAutoMountQueue()
{
    if (m_autoMountRunning || m_autoMountQueue.isEmpty())
        return;
    m_autoMountRunning = true;
    m_currentAutoMountJob = m_autoMountQueue.takeFirst();
    const AutoMountJob job = m_currentAutoMountJob;
    // Le résultat arrive par networkShareAutoMounted (éventuellement de façon
    // synchrone si le partage est déjà monté ou invalide).
    mountNetworkShare(job.server, job.share, job.type, {}, {}, job.mountPoint, true);
}

void GameManager::handleAutoMountResult(const QString &server, const QString &share,
                                        bool success, const QString &mountPoint,
                                        const QString &message)
{
    if (!m_autoMountRunning)
        return;
    const AutoMountJob job = m_currentAutoMountJob;
    m_autoMountRunning = false;
    const QString spec = job.type == QLatin1String("smb")
        ? QStringLiteral("//") + server + QLatin1Char('/') + share
        : server + QLatin1Char(':') + share;

    if (success && !mountPoint.isEmpty()) {
        bool changed = false;
        for (int i = 0; i < m_model->rowCount(); ++i) {
            WineGame g = m_model->gameAt(i);
            const QString exe = g.exePath.trimmed();
            if (exe != job.mountPoint && !exe.startsWith(job.mountPoint + QLatin1Char('/')))
                continue;
            // Ne pas toucher un jeu explicitement associé à un autre partage.
            if (g.networkFiles && !g.networkServer.trimmed().isEmpty()
                && (g.networkServer.trimmed() != job.server
                    || (!g.networkShare.trimmed().isEmpty()
                        && g.networkShare.trimmed() != job.share)))
                continue;
            bool rowChanged = false;
            if (mountPoint != job.mountPoint) {
                g.exePath = mountPoint + exe.mid(job.mountPoint.size());
                rowChanged = true;
            }
            if (g.networkServer.trimmed().isEmpty()) {
                g.networkServer = job.server;
                g.networkFiles = true;
                rowChanged = true;
            }
            if (g.networkShare.trimmed().isEmpty()) {
                g.networkShare = job.share;
                rowChanged = true;
            }
            if (g.networkType.trimmed().isEmpty()) {
                g.networkType = job.type;
                rowChanged = true;
            }
            if (rowChanged) {
                m_model->updateGame(i, g);
                changed = true;
            }
        }
        if (changed)
            saveLibrary();
        appendLog(spec + QStringLiteral(" monté automatiquement dans ") + mountPoint + QStringLiteral("."));
        if (job.launchRow >= 0 && !job.gameId.isEmpty()) {
            int row = -1;
            for (int i = 0; i < m_model->rowCount(); ++i) {
                if (m_model->gameAt(i).id == job.gameId) {
                    row = i;
                    break;
                }
            }
            if (row >= 0)
                QTimer::singleShot(0, this, [this, row]() { launchGame(row); });
        }
    } else if (!success) {
        const QString msg = message.isEmpty()
            ? QStringLiteral("Montage réseau automatique impossible.")
            : message;
        appendLog(spec + QStringLiteral(" : montage automatique échoué — ") + msg);
        if (job.launchRow >= 0 && !job.gameId.isEmpty()) {
            int row = -1;
            for (int i = 0; i < m_model->rowCount(); ++i) {
                if (m_model->gameAt(i).id == job.gameId) {
                    row = i;
                    break;
                }
            }
            if (row >= 0)
                Q_EMIT gameLaunched(row, false, QStringLiteral("Dossier réseau non accessible"));
        }
    }
    QTimer::singleShot(0, this, &GameManager::processAutoMountQueue);
}

QStringList GameManager::discoverNetworkServers() const
{
    QStringList hosts;
    appendAvahiHosts(QStringLiteral("_smb._tcp"), hosts);
    appendAvahiHosts(QStringLiteral("_nfs._tcp"), hosts);
    hosts.sort();
    return hosts;
}

void GameManager::refreshNetworkServers()
{
    struct State {
        QStringList hosts;
        int pending = 2;
    };
    auto state = std::make_shared<State>();
    auto launch = [this, state](const QString &service) {
        auto *proc = new QProcess(this);
        proc->start(QStringLiteral("avahi-browse"),
                    {QStringLiteral("-t"), QStringLiteral("-r"), service, QStringLiteral("-p")});
        auto done = [this, proc, state]() {
            appendAvahiHostsFromOutput(QString::fromLocal8Bit(proc->readAllStandardOutput()), state->hosts);
            proc->deleteLater();
            if (--state->pending == 0) {
                state->hosts.sort();
                Q_EMIT networkServersChanged(state->hosts);
            }
        };
        connect(proc, &QProcess::finished, this,
                [this, proc, done](int, QProcess::ExitStatus) { done(); });
        connect(proc, &QProcess::errorOccurred, this,
                [this, proc, done](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) {
                proc->deleteLater();
                done();
            }
        });
        QTimer::singleShot(3500, proc, [proc]() {
            if (proc->state() != QProcess::NotRunning)
                proc->kill();
        });
    };
    // Un seul timer par processus pourrait compter deux fois si finished arrive
    // après le kill ; on s'appuie sur finished/errorOccurred uniquement, et le
    // timer tue seulement le processus (finished sera émis après le kill).
    launch(QStringLiteral("_smb._tcp"));
    launch(QStringLiteral("_nfs._tcp"));
}

QVariantList GameManager::discoverNetworkShares(const QString &server) const
{
    QVariantList shares;
    const QString host = server.trimmed();
    if (host.isEmpty())
        return shares;
    {
        QProcess proc;
        proc.start(QStringLiteral("smbclient"),
                   {QStringLiteral("-L"), QStringLiteral("//") + host,
                    QStringLiteral("-N"), QStringLiteral("-g")});
        if (proc.waitForStarted(3000)) {
            if (!proc.waitForFinished(4000)) {
                proc.kill();
                proc.waitForFinished(1000);
            }
            appendSmbSharesFromOutput(QString::fromLocal8Bit(proc.readAllStandardOutput()), shares);
        }
    }
    {
        QProcess proc;
        proc.start(QStringLiteral("showmount"), {QStringLiteral("-e"), host});
        if (proc.waitForStarted(3000)) {
            if (!proc.waitForFinished(4000)) {
                proc.kill();
                proc.waitForFinished(1000);
            }
            appendNfsShowmountOutput(QString::fromLocal8Bit(proc.readAllStandardOutput()), shares);
        }
    }
    if (shares.isEmpty()) {
        QProcess proc;
        proc.start(QStringLiteral("avahi-browse"),
                   {QStringLiteral("-t"), QStringLiteral("-r"), QStringLiteral("_nfs._tcp"), QStringLiteral("-p")});
        if (proc.waitForStarted(3000)) {
            if (!proc.waitForFinished(3000)) {
                proc.kill();
                proc.waitForFinished(1000);
            }
            appendNfsAvahiOutput(QString::fromLocal8Bit(proc.readAllStandardOutput()), host, shares);
        }
    }
    return shares;
}

void GameManager::refreshNetworkShares(const QString &server)
{
    const QString host = server.trimmed();
    if (host.isEmpty()) {
        Q_EMIT networkSharesChanged(host, {});
        return;
    }
    struct State {
        QVariantList shares;
        QString host;
        int pending = 2;
    };
    auto state = std::make_shared<State>();
    state->host = host;

    auto finish = [this, state]() {
        if (--state->pending > 0)
            return;
        if (state->shares.isEmpty()) {
            // Repli Avahi NFS si rien trouvé.
            auto *proc = new QProcess(this);
            proc->start(QStringLiteral("avahi-browse"),
                        {QStringLiteral("-t"), QStringLiteral("-r"),
                         QStringLiteral("_nfs._tcp"), QStringLiteral("-p")});
            auto done = [this, proc, state]() {
                appendNfsAvahiOutput(QString::fromLocal8Bit(proc->readAllStandardOutput()),
                                     state->host, state->shares);
                proc->deleteLater();
                Q_EMIT networkSharesChanged(state->host, state->shares);
            };
            connect(proc, &QProcess::finished, this, [done](int, QProcess::ExitStatus) { done(); });
            connect(proc, &QProcess::errorOccurred, this,
                    [proc, done](QProcess::ProcessError error) {
                if (error == QProcess::FailedToStart) {
                    proc->deleteLater();
                    done();
                }
            });
            QTimer::singleShot(3000, proc, [proc]() {
                if (proc->state() != QProcess::NotRunning)
                    proc->kill();
            });
            return;
        }
        Q_EMIT networkSharesChanged(state->host, state->shares);
    };

    // SMB
    {
        auto *proc = new QProcess(this);
        proc->start(QStringLiteral("smbclient"),
                    {QStringLiteral("-L"), QStringLiteral("//") + host,
                     QStringLiteral("-N"), QStringLiteral("-g")});
        auto done = [this, proc, state, finish]() {
            appendSmbSharesFromOutput(QString::fromLocal8Bit(proc->readAllStandardOutput()), state->shares);
            proc->deleteLater();
            finish();
        };
        connect(proc, &QProcess::finished, this, [done](int, QProcess::ExitStatus) { done(); });
        connect(proc, &QProcess::errorOccurred, this,
                [proc, done](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) {
                proc->deleteLater();
                done();
            }
        });
        QTimer::singleShot(4000, proc, [proc]() {
            if (proc->state() != QProcess::NotRunning)
                proc->kill();
        });
    }
    // NFS showmount
    {
        auto *proc = new QProcess(this);
        proc->start(QStringLiteral("showmount"), {QStringLiteral("-e"), host});
        auto done = [this, proc, state, finish]() {
            appendNfsShowmountOutput(QString::fromLocal8Bit(proc->readAllStandardOutput()), state->shares);
            proc->deleteLater();
            finish();
        };
        connect(proc, &QProcess::finished, this, [done](int, QProcess::ExitStatus) { done(); });
        connect(proc, &QProcess::errorOccurred, this,
                [proc, done](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) {
                proc->deleteLater();
                done();
            }
        });
        QTimer::singleShot(4000, proc, [proc]() {
            if (proc->state() != QProcess::NotRunning)
                proc->kill();
        });
    }
}

bool GameManager::privilegedCommand(const QString &script, QString &program,
                                    QStringList &arguments) const
{
    if (geteuid() == 0) {
        program = QStringLiteral("/bin/sh");
        arguments = {QStringLiteral("-c"), script};
        return true;
    }
    const QString sudo = QStandardPaths::findExecutable(QStringLiteral("sudo"));
    const QString pkexec = QStandardPaths::findExecutable(QStringLiteral("pkexec"));
    if (!sudo.isEmpty()) {
        QProcess probe;
        probe.start(sudo, {QStringLiteral("-n"), QStringLiteral("true")});
        if (probe.waitForStarted(500) && probe.waitForFinished(1000)
            && probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0) {
            program = sudo;
            arguments = {QStringLiteral("-n"), QStringLiteral("/bin/sh"), QStringLiteral("-c"), script};
            return true;
        }
        if (probe.state() != QProcess::NotRunning) {
            probe.kill();
            probe.waitForFinished(200);
        }
    }
    if (!pkexec.isEmpty()) {
        program = pkexec;
        arguments = {QStringLiteral("/bin/sh"), QStringLiteral("-c"), script};
        return true;
    }
    return false;
}

void GameManager::mountNetworkShare(const QString &server, const QString &share,
                                    const QString &type, const QString &user,
                                    const QString &password,
                                    const QString &preferredMountPoint,
                                    bool automatic)
{
    const QString host = server.trimmed();
    const QString remote = share.trimmed();
    const QString kind = type.trimmed().toLower();
    auto notify = [this, automatic](const QString &s, const QString &sh, bool ok,
                                    const QString &mp, const QString &msg) {
        if (automatic)
            Q_EMIT networkShareAutoMounted(s, sh, ok, mp, msg);
        else
            Q_EMIT networkShareMounted(s, sh, ok, mp, msg);
    };
    if (host.isEmpty() || remote.isEmpty()
        || (kind != QLatin1String("smb") && kind != QLatin1String("nfs"))) {
        notify(host, remote, false, QString(),
               QStringLiteral("Serveur ou dossier partagé invalide."));
        return;
    }
    if (!mountHelperAvailable(kind)) {
        const QString msg = kind == QLatin1String("smb")
            ? QStringLiteral("Montage SMB impossible : mount.cifs absent (installez cifs-utils).")
            : QStringLiteral("Montage NFS impossible : mount.nfs absent (installez nfs-utils).");
        appendLog(msg);
        notify(host, remote, false, QString(), msg);
        return;
    }

    const QString spec = kind == QLatin1String("smb")
        ? QStringLiteral("//") + host + QLatin1Char('/') + remote
        : host + QLatin1Char(':') + remote;

    // Même partage déjà monté : on réutilise son point de montage.
    const QString existing = findExistingMount(spec);
    if (!existing.isEmpty()) {
        appendLog(QStringLiteral("Partage déjà monté : %1 → %2").arg(spec, existing));
        notify(host, remote, true, existing,
               QStringLiteral("Partage déjà monté dans %1.").arg(existing));
        return;
    }
    const QString specKey = spec.toLower();
    if (m_pendingMountSources.contains(specKey)) {
        const QString msg = QStringLiteral("Montage déjà en cours pour ce partage.");
        appendLog(msg);
        notify(host, remote, false, QString(), msg);
        return;
    }
    m_pendingMountSources.insert(specKey);

    int index = 0;
    QString mountPoint;
    // Pour un remontage automatique, on privilégie le point de montage
    // d'origine afin que les chemins déjà enregistrés restent valides.
    static const QRegularExpression preferredRe(QStringLiteral("^/mnt/rp_local\\d+$"));
    if (preferredRe.match(preferredMountPoint).hasMatch()
        && !localMountpointUsed(preferredMountPoint.mid(13).toInt())
        && !m_pendingMounts.contains(preferredMountPoint)) {
        mountPoint = preferredMountPoint;
    } else {
        do {
            mountPoint = QStringLiteral("/mnt/rp_local") + QString::number(index++);
        } while (localMountpointUsed(index - 1) || m_pendingMounts.contains(mountPoint));
    }
    m_pendingMounts.insert(mountPoint);

    std::shared_ptr<QTemporaryFile> credFile;
    QString script;
    if (kind == QLatin1String("smb")) {
        QString opts = QStringLiteral("iocharset=utf8,uid=%1,gid=%2")
                           .arg(getuid()).arg(getgid());
        const QString u = user.trimmed();
        if (u.isEmpty()) {
            opts = QStringLiteral("guest,") + opts;
        } else {
            // Les identifiants passent par un fichier temporaire 0600 au lieu
            // de la ligne de commande (lisible dans ps / /proc).
            QString cleanUser = u;
            QString cleanPass = password;
            cleanUser.remove(QLatin1Char('\n'));
            cleanUser.remove(QLatin1Char('\r'));
            cleanPass.remove(QLatin1Char('\n'));
            cleanPass.remove(QLatin1Char('\r'));
            credFile = std::make_shared<QTemporaryFile>(QDir::tempPath()
                                                        + QStringLiteral("/wml-smb-XXXXXX"));
            if (!credFile->open()) {
                m_pendingMounts.remove(mountPoint);
                m_pendingMountSources.remove(specKey);
                const QString msg = QStringLiteral("Impossible de créer le fichier d'identifiants SMB.");
                appendLog(msg);
                notify(host, remote, false, QString(), msg);
                return;
            }
            credFile->setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            const QByteArray data = (QStringLiteral("username=") + cleanUser
                                     + QStringLiteral("\npassword=") + cleanPass
                                     + QLatin1Char('\n')).toUtf8();
            if (credFile->write(data) != data.size() || !credFile->flush()) {
                m_pendingMounts.remove(mountPoint);
                m_pendingMountSources.remove(specKey);
                const QString msg = QStringLiteral("Impossible d'écrire le fichier d'identifiants SMB.");
                appendLog(msg);
                notify(host, remote, false, QString(), msg);
                return;
            }
            opts = QStringLiteral("credentials=%1,").arg(credFile->fileName()) + opts;
        }
        // Deux tentatives de protocole (SMB 3.0 puis 2.1).
        const QString mk = QStringLiteral("mkdir -p %1").arg(shellQuote(mountPoint));
        const QString try30 = QStringLiteral("mount -t cifs %1 %2 -o %3")
                                  .arg(shellQuote(spec), shellQuote(mountPoint),
                                       shellQuote(opts + QStringLiteral(",vers=3.0")));
        const QString try21 = QStringLiteral("mount -t cifs %1 %2 -o %3")
                                  .arg(shellQuote(spec), shellQuote(mountPoint),
                                       shellQuote(opts + QStringLiteral(",vers=2.1")));
        script = QStringLiteral("%1 && (%2 || %3) || { rmdir %4 2>/dev/null; exit 1; }")
                     .arg(mk, try30, try21, shellQuote(mountPoint));
    } else {
        const QString mk = QStringLiteral("mkdir -p %1").arg(shellQuote(mountPoint));
        const QString mnt = QStringLiteral("mount -t nfs %1 %2")
                                .arg(shellQuote(spec), shellQuote(mountPoint));
        script = QStringLiteral("%1 && %2 || { rmdir %3 2>/dev/null; exit 1; }")
                     .arg(mk, mnt, shellQuote(mountPoint));
    }

    QString program;
    QStringList arguments;
    if (!privilegedCommand(script, program, arguments)) {
        m_pendingMounts.remove(mountPoint);
        m_pendingMountSources.remove(specKey);
        const QString msg = QStringLiteral("Montage impossible : ni sudo ni pkexec disponible.");
        appendLog(msg);
        notify(host, remote, false, QString(), msg);
        return;
    }

    auto *proc = new QProcess(this);
    proc->setProcessChannelMode(QProcess::MergedChannels);
            connect(proc, &QProcess::finished, this,
            [this, proc, host, remote, mountPoint, specKey, credFile, notify](int exitCode, QProcess::ExitStatus status) {
                const QString output = QString::fromLocal8Bit(proc->readAll()).trimmed();
                proc->deleteLater();
                m_pendingMounts.remove(mountPoint);
                m_pendingMountSources.remove(specKey);
                bool ok = (status == QProcess::NormalExit && exitCode == 0);
                if (ok) {
                    ok = false;
                    for (const MountEntry &entry : readMounts()) {
                        if (QDir::cleanPath(entry.mountPoint) == mountPoint) {
                            ok = true;
                            break;
                        }
                    }
                }
                if (ok) {
                    appendLog(QStringLiteral("Partage réseau monté : %1:%2 → %3")
                                  .arg(host, remote, mountPoint));
                    notify(host, remote, true, mountPoint,
                           QStringLiteral("Partage monté dans %1.").arg(mountPoint));
                } else {
                    const QString msg = output.isEmpty()
                        ? QStringLiteral("Échec du montage (code %1).").arg(exitCode)
                        : output;
                    appendLog(QStringLiteral("Échec du montage de %1:%2 : %3").arg(host, remote, msg));
                    notify(host, remote, false, QString(), msg);
                }
            });
            connect(proc, &QProcess::errorOccurred, this,
            [this, proc, host, remote, mountPoint, specKey, credFile, notify](QProcess::ProcessError error) {
                if (error != QProcess::FailedToStart)
                    return;
                proc->deleteLater();
                m_pendingMounts.remove(mountPoint);
                m_pendingMountSources.remove(specKey);
                const QString msg = QStringLiteral("Impossible de démarrer la commande de montage.");
                appendLog(msg);
                notify(host, remote, false, QString(), msg);
            });
    appendLog(QStringLiteral("Montage de %1 dans %2…").arg(spec, mountPoint));
    proc->start(program, arguments);
}

QString GameManager::mountedNetworkPath(const QString &path) const
{
    const QString mp = mountPointForPath(path);
    return (!mp.isEmpty() && mountPointIsMounted(mp)) ? mp : QString();
}

QString GameManager::mountedNetworkShare(const QString &server, const QString &share,
                                         const QString &type) const
{
    const QString host = server.trimmed();
    const QString remote = share.trimmed();
    const QString kind = type.trimmed().toLower();
    if (host.isEmpty() || remote.isEmpty()
        || (kind != QLatin1String("smb") && kind != QLatin1String("nfs")))
        return QString();
    const QString spec = kind == QLatin1String("smb")
        ? QStringLiteral("//") + host + QLatin1Char('/') + remote
        : host + QLatin1Char(':') + remote;
    return findExistingMount(spec);
}

void GameManager::unmountNetworkMount(const QString &mountPoint)
{
    const QString mp = QDir::cleanPath(mountPoint.trimmed());
    static const QRegularExpression mountPointRe(QStringLiteral("^/mnt/rp_local\\d+$"));
    if (!mountPointRe.match(mp).hasMatch()) {
        Q_EMIT networkShareUnmounted(mp, false,
                                     QStringLiteral("Point de montage invalide."));
        return;
    }
    if (m_pendingUnmounts.contains(mp)) {
        Q_EMIT networkShareUnmounted(mp, false,
                                     QStringLiteral("Démontage déjà en cours."));
        return;
    }
    bool mounted = false;
    for (const MountEntry &entry : readMounts()) {
        if (QDir::cleanPath(entry.mountPoint) == mp) {
            mounted = true;
            break;
        }
    }
    if (!mounted) {
        Q_EMIT networkShareUnmounted(mp, false,
                                     QStringLiteral("Ce point de montage n'est pas monté."));
        return;
    }
    const QString script = QStringLiteral("umount %1 && rmdir %1 2>/dev/null")
                               .arg(shellQuote(mp));
    QString program;
    QStringList arguments;
    if (!privilegedCommand(script, program, arguments)) {
        Q_EMIT networkShareUnmounted(mp, false,
                                     QStringLiteral("Démontage impossible : ni sudo ni pkexec disponible."));
        return;
    }
    m_pendingUnmounts.insert(mp);
    auto *proc = new QProcess(this);
    proc->setProcessChannelMode(QProcess::MergedChannels);
    connect(proc, &QProcess::finished, this,
            [this, proc, mp](int exitCode, QProcess::ExitStatus status) {
                const QString output = QString::fromLocal8Bit(proc->readAll()).trimmed();
                proc->deleteLater();
                m_pendingUnmounts.remove(mp);
                const bool ok = (status == QProcess::NormalExit && exitCode == 0);
                if (ok) {
                    m_resolvedNetworkCache.clear();
                    appendLog(QStringLiteral("Partage démonté : ") + mp);
                    Q_EMIT networkShareUnmounted(mp, true,
                                                 QStringLiteral("Partage démonté de %1.").arg(mp));
                } else {
                    const QString msg = output.isEmpty()
                        ? QStringLiteral("Échec du démontage (code %1).").arg(exitCode)
                        : output;
                    appendLog(QStringLiteral("Échec du démontage de %1 : %2").arg(mp, msg));
                    Q_EMIT networkShareUnmounted(mp, false, msg);
                }
            });
    connect(proc, &QProcess::errorOccurred, this,
            [this, proc, mp](QProcess::ProcessError error) {
                if (error != QProcess::FailedToStart)
                    return;
                proc->deleteLater();
                m_pendingUnmounts.remove(mp);
                Q_EMIT networkShareUnmounted(mp, false,
                                             QStringLiteral("Impossible de démarrer la commande de démontage."));
            });
    appendLog(QStringLiteral("Démontage de %1…").arg(mp));
    proc->start(program, arguments);
}

QString GameManager::resolveNetworkPath(const QString &path) const
{
    QString input = path.trimmed();
    if (input.isEmpty())
        return input;

    // UNC Windows -> URL smb://
    if (input.startsWith(QLatin1String("\\\\")))
        input = uncToUrl(input);

    // Chemin local déjà accessible : rien à faire.
    if (QFileInfo::exists(input))
        return input;

    QUrl url(input);
    if (!url.isValid() || url.scheme().isEmpty() || url.isLocalFile())
        return path.trimmed();

    const QString cached = m_resolvedNetworkCache.value(input);
    if (!cached.isEmpty() && QFileInfo::exists(cached))
        return cached;

    const QStringList cands = candidateRelativePaths(url);
    auto findResolved = [&cands]() -> QString {
        for (const QString &root : networkMountRoots()) {
            QDir rootDir(root);
            if (!rootDir.exists())
                continue;
            const QFileInfoList mounts = rootDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QFileInfo &mountInfo : mounts) {
                for (const QString &cand : cands) {
                    const QString candidate = mountInfo.absoluteFilePath() + cand;
                    if (QFileInfo::exists(candidate))
                        return candidate;
                }
            }
            for (const QString &cand : cands) {
                const QString candidate = root + cand;
                if (QFileInfo::exists(candidate))
                    return candidate;
            }
        }
        return {};
    };

    // Chercher d'abord un montage déjà présent (évite un appel gio bloquant).
    QString resolved = findResolved();
    if (resolved.isEmpty()) {
        // Tenter le montage automatique (l'emplacement et son parent).
        tryMountRemote(url.toString());
        QUrl parentUrl = url;
        if (!parentUrl.path().isEmpty() && parentUrl.path() != QLatin1String("/")) {
            QString p = parentUrl.path();
            const int idx = p.lastIndexOf(QLatin1Char('/'));
            if (idx > 0)
                p = p.left(idx);
            else
                p = QStringLiteral("/");
            parentUrl.setPath(p);
            tryMountRemote(parentUrl.toString());
        }
        resolved = findResolved();
    }
    if (!resolved.isEmpty()) {
        m_resolvedNetworkCache.insert(input, resolved);
        return resolved;
    }

    // Échec : on renvoie le chemin d'origine (Wine ne pourra pas l'utiliser,
    // mais l'utilisateur garde sa saisie).
    return path.trimmed();
}

void GameManager::openPath(const QString &path) const
{
    const QString resolved = resolveNetworkPath(path);
    if (resolved.isEmpty() || !QFileInfo::exists(resolved))
        return;
    QDesktopServices::openUrl(QUrl::fromLocalFile(resolved));
}
