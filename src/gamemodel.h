#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QList>
#include <QSet>
#include <QString>
#include <QVariantMap>
// QML_ELEMENT est défini par QtQml (qqmlintegration.h), pas par QtCore.
#include <QtQml>

// Une entrée de la bibliothèque : une application Windows lancée via Wine.
struct WineGame {
    QString id;
    QString name;
    QString exePath;
    QString args;
    QString prefixPath;
    QString wineBinary;
    QString protonDir;
    QString iconPath;
    bool mangohud = false;
    bool fullscreen = false;
    bool zink = false; // OpenGL (wined3d) via Zink : GL traduit en Vulkan
    bool gamepad = false; // manette à l'écran (manette virtuelle uinput)
    bool wayland = false; // pilote Wayland de Wine (rotation sans sway)
    bool touchMouse = false; // tactile émulé en souris (pilote Wayland)
    int maxHeight = 0;       // plafond de la résolution vue par le jeu (côté court, 0 = aucun ; pilote Wayland)
    bool fsr = false;        // agrandissement FSR 1 par win32u (nécessite le pilote Wayland)
    bool vibration = false;  // les vibrations demandées par le jeu font vibrer le téléphone (avec la manette à l'écran)
    int motionMode = 0;      // 0 aucun, 1 gyroscope → stick droit, 2 inclinaison → stick gauche (axe X)
    double motionSensitivity = 1.0;
    bool fexStats = false;   // statistiques internes de FEX (FEX_PROFILESTATS), seulement utiles à MangoHud ; coûteuses
    int fpsLimit = 0;        // limiteur d'images par seconde (DXVK_FRAME_RATE), 0 = aucun
    bool networkFiles = false; // l'exécutable / le dossier du jeu sont sur un partage réseau
    QString networkServer;     // serveur du partage (pour remonter / réafficher)
    QString networkShare;      // partage (nom SMB ou export NFS)
    QString networkType;       // « smb » ou « nfs »
    bool networkAvailable = true; // dossier réseau actuellement accessible (état volatil)
    qint64 lastPlayed = 0;
};

class GameModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT

public:
    enum Roles {
        IdRole = Qt::UserRole + 1,
        NameRole,
        ExePathRole,
        ArgsRole,
        PrefixPathRole,
        WineBinaryRole,
        ProtonDirRole,
        IconPathRole,
        MangohudRole,
        FullscreenRole,
        GamepadRole,
        ZinkRole,
        WaylandRole,
        TouchMouseRole,
        FsrRole,
        MaxHeightRole,
        VibrationRole,
        MotionModeRole,
        MotionSensitivityRole,
        FexStatsRole,
        FpsLimitRole,
        NetworkFilesRole,
        NetworkServerRole,
        NetworkShareRole,
        NetworkTypeRole,
        NetworkAvailableRole,
        LastPlayedRole,
        RunningRole
    };
    Q_ENUM(Roles)

    explicit GameModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE QVariantMap get(int row) const;

    void addGame(const WineGame &game);
    void updateGame(int row, const WineGame &game);
    void removeGame(int row);
    void setRunning(const QString &id, bool running);
    void setNetworkAvailable(int row, bool available);

    const WineGame &gameAt(int row) const;
    const QList<WineGame> &games() const { return m_games; }

private:
    QList<WineGame> m_games;
    QSet<QString> m_runningIds;
};
