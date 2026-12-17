#pragma once

#include <QHash>
#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QList>
#include <QSet>
#include <QSettings>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
// QML_SINGLETON / QML_ELEMENT sont définis par QtQml (qqmlintegration.h), pas par QtCore.
#include <QtQml>

#include "gamemodel.h"

// Cœur de l'application : bibliothèque persistante (JSON), lancement Wine,
// arrêt via wineserver, création de préfixes, journal d'exécution.
class GameManager : public QObject
{
    Q_OBJECT
    QML_SINGLETON
    QML_ELEMENT

    Q_PROPERTY(GameModel* model READ model CONSTANT)
    Q_PROPERTY(QString logOutput READ logOutput NOTIFY logChanged)
    Q_PROPERTY(QString defaultWineBinary READ defaultWineBinary
               WRITE setDefaultWineBinary NOTIFY defaultWineBinaryChanged)
    Q_PROPERTY(QString defaultProtonDir READ defaultProtonDir
               WRITE setDefaultProtonDir NOTIFY defaultProtonDirChanged)
    Q_PROPERTY(QString defaultPrefixDir READ defaultPrefixDir
               WRITE setDefaultPrefixDir NOTIFY defaultPrefixDirChanged)
    Q_PROPERTY(bool verboseTerminal READ verboseTerminal
               WRITE setVerboseTerminal NOTIFY verboseTerminalChanged)
    Q_PROPERTY(QString viewMode READ viewMode WRITE setViewMode NOTIFY viewModeChanged)
    // Vrai tant qu'un jeu lancé avec la manette à l'écran tourne
    Q_PROPERTY(bool gamepadActive READ gamepadActive NOTIFY gamepadActiveChanged)
    // Au prochain lancement d'un jeu avec la manette, l'éditeur de disposition s'ouvre dans le jeu.
    Q_PROPERTY(bool gamepadEditOnLaunch READ gamepadEditOnLaunch WRITE setGamepadEditOnLaunch NOTIFY gamepadEditOnLaunchChanged)

public:
    explicit GameManager(QObject *parent = nullptr);

    GameModel *model() const { return m_model; }
    QString logOutput() const { return m_log; }
    QString defaultWineBinary() const { return m_defaultWineBinary; }
    void setDefaultWineBinary(const QString &binary);
    QString defaultProtonDir() const { return m_defaultProtonDir; }
    void setDefaultProtonDir(const QString &dir);
    QString defaultPrefixDir() const { return m_defaultPrefixDir; }
    void setDefaultPrefixDir(const QString &dir);
    bool verboseTerminal() const { return m_verboseTerminal; }
    void setVerboseTerminal(bool verbose);
    QString viewMode() const { return m_viewMode; }
    bool gamepadActive() const { return !m_gamepadGames.isEmpty(); }
    bool gamepadEditOnLaunch() const { return m_gamepadEditOnLaunch; }
    void setGamepadEditOnLaunch(bool on);

    void setViewMode(const QString &mode);

    Q_INVOKABLE void addGame(const QString &name, const QString &exePath,
                             const QString &args, const QString &prefixPath,
                             const QString &wineBinary, const QString &protonDir,
                             const QString &iconPath, bool mangohud, bool fullscreen,
                             bool gamepad = false, bool zink = false,
                             bool wayland = false, bool touchMouse = false, bool fsr = false, int maxHeight = 0,
                             bool vibration = false, int motionMode = 0, double motionSensitivity = 1.0,
                             bool fexStats = false, int fpsLimit = 0,
                             bool networkFiles = false,
                             const QString &networkServer = {},
                             const QString &networkShare = {},
                             const QString &networkType = {});
    Q_INVOKABLE void updateGame(int row, const QString &name, const QString &exePath,
                                const QString &args, const QString &prefixPath,
                                const QString &wineBinary, const QString &protonDir,
                                const QString &iconPath, bool mangohud, bool fullscreen,
                                bool gamepad = false, bool zink = false,
                             bool wayland = false, bool touchMouse = false, bool fsr = false, int maxHeight = 0,
                             bool vibration = false, int motionMode = 0, double motionSensitivity = 1.0,
                             bool fexStats = false, int fpsLimit = 0,
                             bool networkFiles = false,
                             const QString &networkServer = {},
                             const QString &networkShare = {},
                             const QString &networkType = {});
    Q_INVOKABLE void removeGame(int row);
    // Re-extrait l'icône de l'exécutable d'un jeu (remplace l'icône actuelle).
    Q_INVOKABLE void refreshIcon(int row);

    Q_INVOKABLE void launchGame(int row);
    // Ouvre l'éditeur de disposition de la manette à l'écran (overlay en mode édition).
    Q_INVOKABLE void editGamepadLayout();
    Q_INVOKABLE void stopGame(int row);

    Q_INVOKABLE void createPrefix(const QString &prefixPath);
    Q_INVOKABLE QString detectWine(const QString &overrideBinary,
                                  const QString &overrideProton = {}) const;

    Q_INVOKABLE QString urlToPath(const QUrl &url) const;
    // Résout un chemin (local ou réseau : smb://, sftp://, nfs://, UNC …) en
    // chemin local utilisable par Wine, en montant automatiquement le partage
    // réseau si nécessaire. Renvoie le chemin d'origine si le montage échoue.
    Q_INVOKABLE QString resolveNetworkPath(const QString &path) const;
    Q_INVOKABLE QString resolvePath(const QString &path) const { return resolveNetworkPath(path); }
    // Découvre les PC partageant des dossiers SMB/NFS sur le réseau local via Avahi.
    // Renvoie la liste des noms d'hôtes (ex. « machine.local »).
    Q_INVOKABLE QStringList discoverNetworkServers() const;
    // Version asynchrone : émet networkServersChanged().
    Q_INVOKABLE void refreshNetworkServers();
    // Liste les dossiers partagés (SMB via smbclient, NFS via showmount / Avahi)
    // d'un serveur. Chaque entrée : { label, share, type }.
    Q_INVOKABLE QVariantList discoverNetworkShares(const QString &server) const;
    // Version asynchrone : émet networkSharesChanged().
    Q_INVOKABLE void refreshNetworkShares(const QString &server);
    // Monte le partage dans /mnt/rp_localN (N = premier numéro libre), de façon
    // asynchrone ; le résultat est signalé par networkShareMounted().
    Q_INVOKABLE void mountNetworkShare(const QString &server, const QString &share,
                                       const QString &type,
                                       const QString &user = {},
                                       const QString &password = {},
                                       const QString &preferredMountPoint = {},
                                       bool automatic = false);
    // Démonte un point de montage /mnt/rp_localN (asynchrone).
    Q_INVOKABLE void unmountNetworkMount(const QString &mountPoint);
    Q_INVOKABLE QString mountedNetworkPath(const QString &path) const;
    Q_INVOKABLE QString mountedNetworkShare(const QString &server, const QString &share,
                                            const QString &type) const;
    Q_INVOKABLE void openPath(const QString &path) const;
    Q_INVOKABLE void clearLog();
    // Fichier où le journal est aussi enregistré quand le mode verbose est actif.
    Q_INVOKABLE QString logFilePath() const;

signals:
    void logChanged();
    void defaultWineBinaryChanged();
    void defaultProtonDirChanged();
    void defaultPrefixDirChanged();
    void verboseTerminalChanged();
    void viewModeChanged();
    void prefixCreationFinished(const QString &path, bool success, const QString &message);
    void gameLaunched(int row, bool success, const QString &message);
    void gamepadActiveChanged();
    void gamepadEditOnLaunchChanged();
    void gamepadUnavailable(const QString &message);
    void networkShareMounted(const QString &server, const QString &share, bool success,
                             const QString &mountPoint, const QString &message);
    void networkShareAutoMounted(const QString &server, const QString &share, bool success,
                                 const QString &mountPoint, const QString &message);
    void networkShareUnmounted(const QString &mountPoint, bool success, const QString &message);
    void networkServersChanged(const QStringList &servers);
    void networkSharesChanged(const QString &server, const QVariantList &shares);

private:
    void loadLibrary();
    void saveLibrary();
    QString libraryFile() const;
    // « Runner » : ce qui exécute réellement le jeu. Soit un binaire Wine
    // classique (wine, Wine-GE, wine64…), soit un dossier Proton / GE-Proton
    // (script « proton », y compris les builds aarch64), lancé via « proton run ».
    struct Runner {
        enum class Kind { None, Wine, Proton };
        Kind kind = Kind::None;
        QString program; // Wine : binaire wine ; Proton : script « proton »
        QString root;    // Proton : racine du dossier GE-Proton
        QString error;   // raison de l'échec quand kind == None
    };
    Runner resolveRunner(const QString &overrideBinary,
                         const QString &overrideProton = {}) const;
    QString runnerWineserver(const Runner &runner) const;
    QString effectiveWinePrefix(const Runner &runner, const QString &prefix) const;
    QProcessEnvironment runnerEnvironment(const Runner &runner, const QString &prefix,
                                          bool fexStats = false) const;
    QString runnerCommand(const Runner &runner, const QStringList &payload,
                          QStringList &arguments) const;
    void logArchitectureHint(const Runner &runner);
    QString defaultPrefixFor(const QString &gameName) const;
    void stopForGame(const WineGame &game);
    // Plein écran : installe des règles de fenêtre KWin (kwinrulesrc) qui
    // forcent le plein écran de sway imbriqué / du bureau virtuel Wine.
    void ensureFullscreenWindowRules(bool enable);
    void applyFullscreenScript();
    void setGamepadGame(const QString &gameId, bool active, int rotation = 0,
                        bool vibration = false, int motionMode = 0, double motionSensitivity = 1.0);
    void appendLog(const QString &line);
    void writeLogFile(const QString &line);
    void appendProcessOutput(const QString &gameName, const QString &text);
    // Dossier de cache des icônes extraites des exécutables.
    QString iconCacheDir() const;
    // Vrai si le chemin d'icône pointe dans le cache automatique (et non
    // vers une image choisie manuellement par l'utilisateur).
    bool isAutoIconPath(const QString &path) const;
    // Extrait l'icône embarquée d'un .exe (wrestool, paquet icoutils) vers un
    // PNG en cache, en gardant la plus grande variante (256×256 quand elle
    // existe) ; renvoie le chemin, ou vide avec la raison dans *error.
    QString extractExeIcon(const WineGame &game, QString *error = nullptr);
    // Extraction d'icône asynchrone : met à jour le jeu par son id quand elle
    // est prête (remplace l'icône auto ; avec force=true remplace tout).
    void queueIconExtraction(const QString &gameId, bool force = false);
    // Vérification rapide (sans montage) de la disponibilité d'un dossier réseau.
    bool networkPathAvailable(const QString &path) const;
    void checkNetworkAvailability();
    // Sonde TCP non bloquante de l'hôte (port SMB 445 ou NFS 2049).
    void probeServer(const QString &host, int port);
    // Remonte automatiquement un partage déjà configuré (jeu sur /mnt/rp_localN).
    struct AutoMountJob {
        QString server, share, type, mountPoint, gameId;
        int launchRow = -1;
    };
    void enqueueAutoMount(const WineGame &game, int launchRow = -1);
    void processAutoMountQueue();
    void handleAutoMountResult(const QString &server, const QString &share, bool success,
                               const QString &mountPoint, const QString &message);

    int findGameRow(const QString &gameId) const;
    // Exécute une commande privilégiée (root, sudo -n ou pkexec) et renvoie
    // le programme + arguments prêts à lancer ; renvoie false si impossible.
    bool privilegedCommand(const QString &script, QString &program,
                           QStringList &arguments) const;

    GameModel *m_model = nullptr;
    QHash<QString, QProcess *> m_processes; // id de jeu -> processus wine
    QString m_log;
    QSettings m_settings;
    QString m_defaultWineBinary;
    QString m_defaultProtonDir;
    QString m_defaultPrefixDir;
    bool m_verboseTerminal = false;
    QString m_viewMode;
    bool m_gamepadEditOnLaunch = false;
    QProcess *m_editProcess = nullptr;    // « --gamepad-overlay --edit » : éditeur de disposition
    QProcess *m_overlayProcess = nullptr; // « --gamepad-overlay » : manette virtuelle + overlay
    QSet<QString> m_gamepadGames; // jeux en cours avec la manette à l'écran
    int m_gamepadRotation = 0;
    QTimer m_networkCheckTimer;
    QSet<QString> m_pendingMounts; // points de montage réservés (montage en cours)
    QSet<QString> m_pendingMountSources; // sources (//hôte/partage ou hôte:/export) en cours de montage
    QSet<QString> m_pendingUnmounts; // points de montage en cours de démontage
    mutable QHash<QString, QString> m_resolvedNetworkCache;
    QHash<QString, bool> m_serverReachable; // « hôte:port » -> dernier état de connexion
    QHash<QString, qint64> m_serverLastProbe; // « hôte:port » -> date de dernière sonde (ms)
    QSet<QString> m_probingServers; // sondes TCP en cours
    QList<AutoMountJob> m_autoMountQueue;
    AutoMountJob m_currentAutoMountJob;
    bool m_autoMountRunning = false;
    QSet<QString> m_autoMountAttempted;
    QHash<QString, quint64> m_iconTokens; // id de jeu -> dernière extraction demandée
    QHash<QString, QProcess *> m_iconProcesses; // id de jeu -> wrestool en cours
};
