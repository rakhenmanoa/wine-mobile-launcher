import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

// Bulle de notification éphémère, affichée en bas de la fenêtre avec une jauge
// fine qui se vide pendant la durée d'affichage (4 s par défaut).
QQC2.Popup {
    id: root

    property string text: ""
    property real gaugeValue: 1

    width: Math.min((parent ? parent.width : Kirigami.Units.gridUnit * 24)
                    - Kirigami.Units.gridUnit * 2,
                    Kirigami.Units.gridUnit * 24)
    x: parent ? (parent.width - width) / 2 : 0
    y: parent ? Math.max(Kirigami.Units.smallSpacing,
                         parent.height - height - Kirigami.Units.largeSpacing * 2) : 0
    padding: 0
    modal: false
    closePolicy: QQC2.Popup.CloseOnPressOutside | QQC2.Popup.CloseOnEscape

    function showMessage(message, duration) {
        const d = duration > 0 ? duration : 4000
        root.text = message
        root.gaugeValue = 1
        gaugeAnim.duration = d
        gaugeAnim.restart()
        hideTimer.interval = d
        hideTimer.restart()
        root.open()
    }

    contentItem: ColumnLayout {
        width: root.availableWidth
        spacing: 0

        QQC2.Label {
            Layout.fillWidth: true
            Layout.leftMargin: Kirigami.Units.largeSpacing
            Layout.rightMargin: Kirigami.Units.largeSpacing
            Layout.topMargin: Kirigami.Units.largeSpacing
            Layout.bottomMargin: Kirigami.Units.smallSpacing
            wrapMode: Text.WordWrap
            text: root.text
        }
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 2
            Layout.minimumHeight: 2
            color: Qt.rgba(0.5, 0.5, 0.5, 0.3)

            Rectangle {
                width: parent.width * Math.max(0, Math.min(1, root.gaugeValue))
                height: parent.height
                color: Kirigami.Theme.highlightColor
            }
        }
    }

    onClosed: {
        hideTimer.stop()
        gaugeAnim.stop()
    }

    NumberAnimation {
        id: gaugeAnim
        target: root
        property: "gaugeValue"
        from: 1
        to: 0
        duration: 4000
    }
    Timer {
        id: hideTimer
        interval: 4000
        onTriggered: root.close()
    }
}
