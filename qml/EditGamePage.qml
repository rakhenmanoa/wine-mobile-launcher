import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import QtQuick.Dialogs
import org.kde.kirigami as Kirigami
import org.rakhenmanoa.wineLauncher

Kirigami.ScrollablePage {
    id: root

    property int gameIndex: -1
    property bool prefixCreating: false
    property var networkServers: []
    property var networkShares: []
    property bool networkShareMounting: false
    property string selectedServer: ""

    title: gameIndex >= 0 ? "Modifier le jeu" : "Nouveau jeu"

    // Chargement des champs : pas de sauvegarde automatique tant que c'est en cours
    property bool loaded: false

    Component.onCompleted: {
        if (gameIndex >= 0) {
            const g = GameManager.model.get(gameIndex)
            nameField.text = g.name
            exeField.text = g.exe
            argsField.text = g.args
            prefixField.text = g.prefix
            wineField.text = g.wine
            protonField.text = g.proton
            iconField.text = g.icon
            mangohudCheck.checked = g.mangohud
            fullscreenCheck.checked = g.fullscreen
            gamepadCheck.checked = g.gamepad
            zinkCheck.checked = g.zink
            waylandCheck.checked = g.wayland
            touchMouseCheck.checked = g.touchMouse
            fsrCheck.checked = g.fsr
            maxHeightBox.currentIndex = Math.max(0, maxHeightBox.values.indexOf(g.maxHeight))
            vibrationCheck.checked = g.vibration
            motionModeBox.currentIndex = g.motionMode
            motionSensitivitySlider.value = g.motionSensitivity
            fexStatsCheck.checked = g.fexStats
            fpsLimitBox.currentIndex = Math.max(0, fpsLimitBox.values.indexOf(g.fpsLimit))
            networkFilesCheck.checked = g.networkFiles
        }
        loaded = true
        root.refreshServers()
    }

    function refreshServers() {
        root.networkServers = GameManager.discoverNetworkServers()
        const m = /^smb:\/\/([^\/]+)/.exec(exeField.text)
        const current = m ? m[1] : ""
        if (current !== "" && root.networkServers.indexOf(current) < 0)
            root.networkServers = [current].concat(root.networkServers)
        const idx = root.networkServers.indexOf(current)
        if (idx >= 0) {
            serverBox.currentIndex = idx
            root.selectedServer = current
            root.refreshShares(current)
        } else {
            root.networkShares = []
            root.selectedServer = ""
        }
    }

    function refreshShares(server) {
        if (server === "" || server === undefined) {
            root.networkShares = []
            return
        }
        root.selectedServer = server
        root.networkShares = GameManager.discoverNetworkShares(server)
    }

    // Jeu existant : enregistrement automatique (légèrement différé pendant la frappe)
    function scheduleSave() {
        if (loaded && gameIndex >= 0)
            saveTimer.restart()
    }

    // Quitter la page : on enregistre ce qui est en attente
    Component.onDestruction: {
        if (saveTimer.running) {
            saveTimer.stop()
            root.save(false)
        }
    }

    Timer {
        id: saveTimer
        interval: 700
        onTriggered: root.save(false)
    }

    function save(closePage) {
        if (nameField.text.trim() === "" || exeField.text.trim() === "") {
            // Édition auto : on attend que les champs obligatoires soient remplis
            if (closePage) {
                formError.type = Kirigami.MessageType.Error
                formError.text = "Le nom et le chemin de l'exécutable sont obligatoires."
                formError.visible = true
            }
            return
        }
        formError.visible = false
        if (root.gameIndex >= 0) {
            GameManager.updateGame(root.gameIndex, nameField.text, exeField.text,
                                   argsField.text, prefixField.text, wineField.text,
                                   protonField.text, iconField.text, mangohudCheck.checked,
                                   fullscreenCheck.checked, gamepadCheck.checked, zinkCheck.checked,
                                   waylandCheck.checked, touchMouseCheck.checked, fsrCheck.checked,
                                   maxHeightBox.values[maxHeightBox.currentIndex],
                                   vibrationCheck.checked, motionModeBox.currentIndex,
                                   motionSensitivitySlider.value,
                                   fexStatsCheck.checked,
                                   fpsLimitBox.values[fpsLimitBox.currentIndex],
                                   networkFilesCheck.checked)
        } else {
            GameManager.addGame(nameField.text, exeField.text, argsField.text,
                                prefixField.text, wineField.text, protonField.text,
                                iconField.text, mangohudCheck.checked,
                                fullscreenCheck.checked, gamepadCheck.checked, zinkCheck.checked,
                                   waylandCheck.checked, touchMouseCheck.checked, fsrCheck.checked,
                                   maxHeightBox.values[maxHeightBox.currentIndex],
                                   vibrationCheck.checked, motionModeBox.currentIndex,
                                   motionSensitivitySlider.value,
                                   fexStatsCheck.checked,
                                   fpsLimitBox.values[fpsLimitBox.currentIndex],
                                   networkFilesCheck.checked)
        }
        if (closePage)
            applicationWindow().pageStack.layers.clear()
    }

    Connections {
        target: GameManager
        function onPrefixCreationFinished(path, success, message) {
            root.prefixCreating = false
            prefixMsg.type = success ? Kirigami.MessageType.Positive : Kirigami.MessageType.Error
            prefixMsg.text = message
            prefixMsg.visible = true
        }
        function onNetworkShareMounted(server, share, success, mountPoint, message) {
            root.networkShareMounting = false
            shareMsg.type = success ? Kirigami.MessageType.Positive : Kirigami.MessageType.Error
            shareMsg.text = message
            shareMsg.visible = true
            if (success && mountPoint !== "") {
                exeField.text = mountPoint + "/"
                networkFilesCheck.checked = true
                root.scheduleSave()
            }
        }
    }

    ColumnLayout {
        spacing: Kirigami.Units.largeSpacing

        Kirigami.InlineMessage {
            id: formError

            Layout.fillWidth: true
            showCloseButton: true
            visible: false
        }
        Kirigami.InlineMessage {
            id: prefixMsg

            Layout.fillWidth: true
            showCloseButton: true
            visible: false
        }
        Kirigami.InlineMessage {
            id: shareMsg

            Layout.fillWidth: true
            showCloseButton: true
            visible: false
        }

        QQC2.TabBar {
            id: tabs

            Layout.fillWidth: true
            QQC2.TabButton { text: "Général" }
            QQC2.TabButton { text: "Affichage et graphisme" }
        }

        Kirigami.FormLayout {
            visible: tabs.currentIndex === 0
            wideMode: false
            Layout.fillWidth: true

            QQC2.TextField {
                id: nameField
                onTextEdited: root.scheduleSave()

                Kirigami.FormData.label: "Nom du jeu :"
                Layout.fillWidth: true
                placeholderText: "Ex. : Mon jeu Windows"
            }

            QQC2.CheckBox {
                id: networkFilesCheck
                onToggled: root.scheduleSave()

                Layout.fillWidth: true
                text: "Fichiers sur un dossier réseau (montage automatique)"
            }

            RowLayout {
                Kirigami.FormData.label: "Serveur (réseau, Avahi) :"
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                QQC2.ComboBox {
                    id: serverBox
                    Layout.fillWidth: true
                    enabled: networkFilesCheck.checked
                    model: root.networkServers
                    onActivated: {
                        if (currentIndex >= 0 && currentIndex < root.networkServers.length) {
                            const server = root.networkServers[currentIndex]
                            exeField.text = "smb://" + server + "/"
                            root.refreshShares(server)
                            root.scheduleSave()
                        }
                    }
                }
                QQC2.ToolButton {
                    icon.name: "view-refresh-symbolic"
                    enabled: networkFilesCheck.checked
                    onClicked: root.refreshServers()
                }
            }

            RowLayout {
                Kirigami.FormData.label: "Dossier réseau :"
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                QQC2.ComboBox {
                    id: shareBox
                    Layout.fillWidth: true
                    model: root.networkShares
                    textRole: "label"
                    enabled: root.networkShares.length > 0
                    displayText: root.networkShares.length > 0 ? currentText
                                 : (root.selectedServer !== ""
                                    ? "Aucun partage trouvé" : "Choisir un serveur")
                }
                QQC2.ToolButton {
                    icon.name: "view-refresh-symbolic"
                    enabled: root.selectedServer !== ""
                    onClicked: root.refreshShares(root.selectedServer)
                }
                QQC2.Button {
                    text: root.networkShareMounting ? "Montage…" : "Monter"
                    icon.name: "drive-removable-media-symbolic"
                    enabled: shareBox.currentIndex >= 0 && !root.networkShareMounting
                    onClicked: {
                        const idx = shareBox.currentIndex
                        if (idx < 0 || idx >= root.networkShares.length)
                            return
                        const s = root.networkShares[idx]
                        root.networkShareMounting = true
                        shareMsg.visible = false
                        GameManager.mountNetworkShare(root.selectedServer, s.share, s.type)
                    }
                }
                QQC2.BusyIndicator {
                    visible: root.networkShareMounting
                    running: root.networkShareMounting
                }
            }

            RowLayout {
                Kirigami.FormData.label: "Exécutable (.exe) :"
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                QQC2.TextField {
                    id: exeField
                    onTextEdited: root.scheduleSave()

                    Layout.fillWidth: true
                    placeholderText: "/chemin/vers/jeu.exe"
                }
                QQC2.ToolButton {
                    icon.name: "document-open-folder-symbolic"
                    onClicked: exeDialog.open()
                }
            }

            QQC2.TextField {
                id: argsField
                onTextEdited: root.scheduleSave()

                Kirigami.FormData.label: "Arguments :"
                Layout.fillWidth: true
                placeholderText: "optionnels, séparés par des espaces"
            }

            RowLayout {
                Kirigami.FormData.label: "Préfixe Wine :"
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                QQC2.TextField {
                    id: prefixField
                    onTextEdited: root.scheduleSave()

                    Layout.fillWidth: true
                    placeholderText: "vide → préfixe automatique"
                }
                QQC2.ToolButton {
                    icon.name: "document-open-folder-symbolic"
                    onClicked: prefixDialog.open()
                }
            }

            RowLayout {
                Kirigami.FormData.label: "Binaire Wine :"
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                QQC2.TextField {
                    id: wineField
                    onTextEdited: root.scheduleSave()

                    Layout.fillWidth: true
                    placeholderText: GameManager.defaultWineBinary !== ""
                                     ? GameManager.defaultWineBinary : "défaut (wine système)"
                }
                QQC2.ToolButton {
                    icon.name: "document-open-folder-symbolic"
                    onClicked: wineDialog.open()
                }
            }

            RowLayout {
                Kirigami.FormData.label: "GE-Proton :"
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                QQC2.TextField {
                    id: protonField
                    onTextEdited: root.scheduleSave()

                    Layout.fillWidth: true
                    placeholderText: GameManager.defaultProtonDir !== ""
                                     ? GameManager.defaultProtonDir : "aucun (dossier GE-Proton)"
                }
                QQC2.ToolButton {
                    icon.name: "document-open-folder-symbolic"
                    onClicked: protonDialog.open()
                }
            }

            QQC2.CheckBox {
                id: mangohudCheck
                onToggled: root.scheduleSave()

                Layout.fillWidth: true
                text: "Overlay MangoHud (FPS, CPU/GPU)"
            }

            QQC2.CheckBox {
                id: fexStatsCheck
                onToggled: root.scheduleSave()

                Layout.fillWidth: true
                text: "Statistiques FEX pour MangoHud (ralentit le jeu)"
            }

            RowLayout {
                Kirigami.FormData.label: "Icône :"
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                Kirigami.Icon {
                    Layout.preferredWidth: Kirigami.Units.iconSizes.smallMedium
                    Layout.preferredHeight: Kirigami.Units.iconSizes.smallMedium
                    source: iconField.text !== "" ? iconField.text : "applications-games"
                }
                QQC2.TextField {
                    id: iconField
                    onTextEdited: root.scheduleSave()

                    Layout.fillWidth: true
                    placeholderText: "image du jeu (optionnel)"
                }
                QQC2.ToolButton {
                    icon.name: "document-open-folder-symbolic"
                    onClicked: iconDialog.open()
                }
            }
        }

        Kirigami.FormLayout {
            id: displayForm

            visible: tabs.currentIndex === 1
            wideMode: false
            Layout.fillWidth: true

            QQC2.ComboBox {
                id: fpsLimitBox
                Kirigami.FormData.label: "Limite d'images :"
                readonly property var values: [0, 20, 24, 30, 40, 45, 60, 90, 120]
                Layout.fillWidth: true
                model: ["Aucune limite", "20 fps", "24 fps", "30 fps", "40 fps", "45 fps", "60 fps", "90 fps", "120 fps"]
                onActivated: root.scheduleSave()
            }

            QQC2.CheckBox {
                id: fullscreenCheck
                onToggled: root.scheduleSave()

                Layout.fillWidth: true
                text: "Démarrer en plein écran (paysage)"
            }

            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                opacity: 0.8
                text: "Plein écran paysage : par défaut le jeu tourne dans un sway imbriqué (pacman -S sway) dont la sortie est pivotée de 90° — seul le jeu est pivoté, pas l'écran du système. Avec le pilote Wayland ci-dessous, la rotation est faite par Wine lui-même, sans sway. Sans sway ni Wayland : bureau virtuel Wine, sans rotation d'image. Le jeu démarre en fenêtré, puis le launcher le passe en plein écran via KWin (qdbus6, paquet qt6-tools)."
            }

            QQC2.CheckBox {
                id: waylandCheck
                onToggled: root.scheduleSave()

                Layout.fillWidth: true
                text: "Pilote Wayland de Wine (sans Xwayland)"
            }

            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                opacity: 0.8
                text: "Active PROTON_ENABLE_WAYLAND. Avec le plein écran, l'image est pivotée par Wine (WINE_WAYLAND_ROTATE) : nécessite le winewayland.so modifié dans GE-Proton ; sinon pas de rotation."
            }

            QQC2.CheckBox {
                id: touchMouseCheck
                onToggled: root.scheduleSave()

                enabled: waylandCheck.checked
                Layout.fillWidth: true
                text: "Tactile émulé en souris"
            }

            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                opacity: 0.8
                text: "Le premier doigt déplace le curseur et clique (WINE_WAYLAND_TOUCH_MOUSE). Utile pour les jeux qui n'écoutent que la souris. Nécessite le pilote Wayland."
            }

            QQC2.Label {
                text: "Résolution maximale vue par le jeu"
                Layout.fillWidth: true
            }

            QQC2.ComboBox {
                id: maxHeightBox
                readonly property var values: [0, 1080, 900, 720, 576, 480, 407]
                enabled: waylandCheck.checked
                Layout.fillWidth: true
                model: ["Aucune limite", "1080p", "900p", "720p", "576p", "480p", "407p (taille logique Plasma, 1/3)"]
                onActivated: root.scheduleSave()
            }

            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                opacity: 0.8
                text: "Plafonne la résolution d'écran annoncée à Wine (côté court, mêmes proportions : WINE_WAYLAND_MAX_HEIGHT). Les jeux qui prennent la résolution de l'écran rendent plus petit ; l'image est ensuite agrandie. Nécessite le winewayland.so modifié."
            }

            QQC2.CheckBox {
                id: fsrCheck
                onToggled: root.scheduleSave()

                enabled: waylandCheck.checked
                Layout.fillWidth: true
                text: "Agrandissement FSR"
            }

            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                opacity: 0.8
                text: "Si tu baisses la résolution du jeu, l'image est agrandie en FSR 1 (plus net qu'un simple étirement) : WINE_FULLSCREEN_FORCE_FSHACK + WINE_FULLSCREEN_FSR. Nécessite le win32u.so modifié et le pilote Wayland ; sans effet à la résolution native."
            }

            QQC2.CheckBox {
                id: zinkCheck

                Layout.fillWidth: true
                text: "OpenGL via Zink (Vulkan)"
                onToggled: root.scheduleSave()
            }

            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                opacity: 0.8
                text: "Pour les jeux OpenGL : Mesa traduit OpenGL en Vulkan (MESA_LOADER_DRIVER_OVERRIDE=zink). Les jeux D3D passent déjà par DXVK/vkd3d (Vulkan) ; utile avec le pilote Wayland, qui ne gère pas OpenGL en direct."
            }

            QQC2.CheckBox {
                id: gamepadCheck

                enabled: fullscreenCheck.checked
                Layout.fillWidth: true
                text: "Manette à l'écran"
                onToggled: root.scheduleSave()
            }

            QQC2.Button {
                Layout.fillWidth: true
                enabled: fullscreenCheck.checked && gamepadCheck.checked
                text: "Modifier la disposition des boutons…"
                icon.name: "configure-symbolic"
                onClicked: GameManager.editGamepadLayout()
            }

            QQC2.CheckBox {
                Layout.fillWidth: true
                enabled: fullscreenCheck.checked && gamepadCheck.checked
                text: "Éditer la disposition au prochain lancement (dans le jeu)"
                checked: GameManager.gamepadEditOnLaunch
                onToggled: GameManager.gamepadEditOnLaunch = checked
            }

            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                opacity: 0.8
                text: "Disponible avec le plein écran. Superpose une manette tactile (sticks, croix, ABXY, L/R/ZL/ZR, −/+) au jeu, vue par Wine comme une manette Xbox 360 (uinput) ; le bouton ⌂ ramène à l'accueil de Plasma. Nécessite l'accès à /dev/uinput (règle udev du paquet, puis redémarrage) ; layer-shell-qt est recommandé."
            }

            QQC2.CheckBox {
                id: vibrationCheck
                enabled: fullscreenCheck.checked && gamepadCheck.checked
                Layout.fillWidth: true
                text: "Vibrations du jeu sur le téléphone"
                onToggled: root.scheduleSave()
            }

            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                opacity: 0.8
                text: "Quand le jeu fait vibrer la manette (XInput), le moteur de vibration du téléphone vibre. Le vibreur est cherché parmi les périphériques à retour de force (/dev/input/event*, hors manettes) puis les LED « vibrator » ; PHONE_HAPTICS_DEVICE=/dev/input/eventN force un périphérique. Ce qui est trouvé s'affiche dans le journal au lancement."
            }

            QQC2.Label {
                text: "Mouvement du téléphone"
                Layout.fillWidth: true
            }

            QQC2.ComboBox {
                id: motionModeBox
                enabled: fullscreenCheck.checked && gamepadCheck.checked
                Layout.fillWidth: true
                model: ["Désactivé", "Gyroscope → stick droit (visée)", "Inclinaison → stick gauche (volant)"]
                onActivated: root.scheduleSave()
            }

            RowLayout {
                Layout.fillWidth: true
                visible: motionModeBox.currentIndex > 0
                QQC2.Label { text: "Sensibilité" }
                QQC2.Slider {
                    id: motionSensitivitySlider
                    Layout.fillWidth: true
                    enabled: fullscreenCheck.checked && gamepadCheck.checked
                    from: 0.25
                    to: 4.0
                    stepSize: 0.25
                    value: 1.0
                    onMoved: root.scheduleSave()
                }
                QQC2.Label { text: motionSensitivitySlider.value.toFixed(2) }
            }

            QQC2.Label {
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                opacity: 0.8
                text: "Lit l'accéléromètre et le gyroscope du téléphone (IIO, /sys/bus/iio/devices) et les envoie comme un stick de la manette virtuelle, qui passe après le stick tactile quand on le touche. Le sens suit la rotation du jeu. Gyroscope : la vitesse de rotation du téléphone pilote le stick droit. Inclinaison : pencher le téléphone à gauche / droite (volant) pilote l'axe X du stick gauche."
            }
        }

        QQC2.Button {
            Layout.fillWidth: true
            visible: root.gameIndex < 0
            highlighted: true
            text: "Ajouter le jeu"
            icon.name: "list-add-symbolic"
            onClicked: root.save(true)
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Kirigami.Units.smallSpacing

            QQC2.Button {
                text: root.prefixCreating ? "Création du préfixe…" : "Créer / initialiser ce préfixe"
                icon.name: "folder-new-symbolic"
                enabled: prefixField.text.trim() !== "" && !root.prefixCreating
                onClicked: {
                    root.prefixCreating = true
                    prefixMsg.visible = false
                    GameManager.createPrefix(prefixField.text.trim())
                }
            }
            QQC2.BusyIndicator {
                visible: root.prefixCreating
                running: root.prefixCreating
            }
        }

        QQC2.Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: "Le préfixe Wine est un dossier isolé qui contient tout le « disque C: » virtuel du jeu. Un préfixe par jeu évite les conflits entre applications."
            opacity: 0.8
        }
    }

    FileDialog {
        id: exeDialog

        nameFilters: ["Applications Windows (*.exe *.msi *.bat *.lnk)", "Tous les fichiers (*)"]
        onAccepted: { exeField.text = GameManager.urlToPath(selectedFile); root.scheduleSave() }
    }
    FolderDialog {
        id: prefixDialog

        onAccepted: { prefixField.text = GameManager.urlToPath(selectedFolder); root.scheduleSave() }
    }
    FileDialog {
        id: wineDialog

        nameFilters: ["Tous les fichiers (*)"]
        onAccepted: { wineField.text = GameManager.urlToPath(selectedFile); root.scheduleSave() }
    }
    FolderDialog {
        id: protonDialog

        onAccepted: { protonField.text = GameManager.urlToPath(selectedFolder); root.scheduleSave() }
    }
    FileDialog {
        id: iconDialog

        nameFilters: ["Images (*.png *.jpg *.jpeg *.svg *.ico *.bmp)", "Tous les fichiers (*)"]
        onAccepted: { iconField.text = GameManager.urlToPath(selectedFile); root.scheduleSave() }
    }
}
