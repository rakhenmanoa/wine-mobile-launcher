#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QTimer>

#include "phonehardware.h"

class QSocketNotifier;
class VirtualGamepad;

// Ce que le téléphone apporte à la manette virtuelle :
//  - vibrations : les effets de retour de force (FF_RUMBLE) que Wine envoie à la manette Xbox 360 virtuelle
//    font vibrer le moteur du téléphone (option par jeu) ;
//  - mouvement : gyroscope → stick droit (visée), ou inclinaison → stick gauche (volant), option par jeu.
//
// Les requêtes de retour de force sont toujours traitées (même sans vibreur) : sans cela le jeu resterait
// bloqué dans l'appel système qui envoie l'effet, jusqu'à 30 s.
class PhoneFeatures : public QObject
{
    Q_OBJECT

public:
    enum MotionMode {
        MotionOff = 0,
        GyroToRightStick = 1, // vitesse de rotation → stick droit
        TiltToLeftStick = 2,  // inclinaison gauche / droite → stick gauche (axe X)
    };

    // rotation : rotation de l'image du jeu, 0 / 90 (sens horaire) / 180 / 270
    PhoneFeatures(VirtualGamepad *pad, int rotation, bool vibration, int motionMode,
                  double sensitivity, QObject *parent = nullptr);
    ~PhoneFeatures() override;

    void start();

    // Repère de l'écran (x droite, y haut, z vers l'extérieur) → repère de l'image du jeu.
    static void toGameFrame(int rotation, const double in[3], double out[3]);

private:
    struct Effect {
        double strength = 0.0;
        int lengthMs = 0; // 0 : jusqu'à l'arrêt
    };

    void onPadReadable();
    void tickEffects();
    void updateVibration();
    void tickMotion();

    VirtualGamepad *m_pad;
    int m_rotation;
    bool m_vibration;
    int m_motionMode;
    double m_sensitivity;

    QSocketNotifier *m_notifier = nullptr;
    PhoneHw::Haptics m_haptics;
    QHash<int, Effect> m_effects;
    QHash<int, QElapsedTimer> m_playing;
    double m_gain = 1.0;
    QTimer m_effectTimer;

    PhoneHw::Imu m_imu;
    QTimer m_motionTimer;
    double m_gyroBias[3] = {0, 0, 0};
    double m_tilt = 0.0;
};
