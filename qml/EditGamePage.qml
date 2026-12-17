import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import QtQuick.Dialogs
import org.kde.kirigami as Kirigami
import org.rakhenmanoa.wineLauncher

Kirigami.ScrollablePage {
    id: root

    component InfoButton: QQC2.ToolButton {
        id: info
        property string description: ""
        property real gaugeValue: 1

        flat: true
        display: QQC2.AbstractButton.IconOnly
        icon.name: "dialog-information-symbolic"
        implicitWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing * 2
        implicitHeight: implicitWidth
        QQC2.ToolTip.visible: hovered
        QQC2.ToolTip.text: "Afficher la description"
        onClicked: infoPopup.opened ? infoPopup.close() : infoPopup.open()

        QQC2.Popup {
            id: infoPopup
            parent: info.Window.contentItem
            width: Math.min(info.Window.width - Kirigami.Units.gridUnit * 2,
                            Kirigami.Units.gridUnit * 24)
            x: Math.max(Kirigami.Units.smallSpacing, (info.Window.width - width) / 2)
            y: Math.max(Kirigami.Units.smallSpacing,
                        info.Window.height - height - Kirigami.Units.largeSpacing * 2)
            padding: 0
            modal: false
            closePolicy: QQC2.Popup.CloseOnPressOutside | QQC2.Popup.CloseOnEscape
            contentItem: ColumnLayout {
                width: infoPopup.availableWidth
                spacing: 0

                QQC2.Label {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    Layout.topMargin: Kirigami.Units.largeSpacing
                    Layout.bottomMargin: Kirigami.Units.smallSpacing
                    wrapMode: Text.WordWrap
                    text: info.description
                }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 2
                    Layout.minimumHeight: 2
                    color: Qt.rgba(0.5, 0.5, 0.5, 0.3)

                    Rectangle {
                        width: parent.width * Math.max(0, Math.min(1, info.gaugeValue))
                        height: parent.height
                        color: Kirigami.Theme.highlightColor
                    }
                }
            }
            onAboutToShow: {
                info.gaugeValue = 1
                infoGaugeAnim.restart()
                infoHideTimer.restart()
            }
            onAboutToHide: {
                infoHideTimer.stop()
                infoGaugeAnim.stop()
            }
        }
        NumberAnimation {
            id: infoGaugeAnim
            target: info
            property: "gaugeValue"
            from: 1
            to: 0
            duration: 4000
        }
        Timer {
            id: infoHideTimer
            interval: 4000
            onTriggered: infoPopup.close()
        }
    }

    property int gameIndex: -1
    property bool prefixCreating: false
    property var networkServers: []
    property var networkShares: []
    property bool networkShareMounting: false
    property bool networkUnmounting: false
    property bool discoveringServers: false
    property bool discoveringShares: false
    property string selectedServer: ""
    property string networkServer: ""
    property string networkShare: ""
    property string networkType: ""
    property string pendingShare: ""
    property string pendingType: ""
    property string mountedExePoint: ""
    property bool selectedShareMounted: false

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
            root.networkServer = g.networkServer || ""
            root.networkShare = g.networkShare || ""
            root.networkType = g.networkType || ""
        }
        loaded = true
        root.refreshServers()
        root.refreshMountState()
    }

    // État réel des montages : boutons Monter / Démonter grisés selon que le
    // partage ou le dossier du jeu est effectivement monté.
    function refreshMountState() {
        const mp = GameManager.mountedNetworkPath(exeField.text.trim())
        if (root.mountedExePoint !== mp)
            root.mountedExePoint = mp
        let mounted = false
        if (networkFilesCheck.checked && shareBox.currentIndex >= 0
            && shareBox.currentIndex < root.networkShares.length) {
            const s = root.networkShares[shareBox.currentIndex]
            mounted = GameManager.mountedNetworkShare(root.selectedServer, s.share, s.type) !== ""
        }
        if (root.selectedShareMounted !== mounted)
            root.selectedShareMounted = mounted
    }

    // Serveur associé au jeu : champ enregistré, sinon déduit de l'exécutable
    // (smb://, nfs://, UNC ou /mnt/rp_localN).
    function currentServer() {
        if (root.networkServer !== "")
            return root.networkServer
        const t = exeField.text.trim()
        let m = /^(?:smb|nfs):\/\/([^\/]+)/i.exec(t)
        if (m)
            return m[1]
        m = /^\\\\{2}([^\\]+)\\/.exec(t)
        if (m)
            return m[1]
        return ""
    }

    function refreshServers() {
        if (root.discoveringServers)
            return
        root.discoveringServers = true
        GameManager.refreshNetworkServers()
    }

    function refreshShares(server) {
        server = (server || "").trim()
        if (server === "") {
            root.networkShares = []
            root.selectedServer = ""
            return
        }
        root.selectedServer = server
        root.discoveringShares = true
        root.networkShares = []
        shareBox.currentIndex = -1
        GameManager.refreshNetworkShares(server)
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
    Timer {
        interval: 2000
        repeat: true
        running: networkFilesCheck.checked
        onTriggered: root.refreshMountState()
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
                                   networkFilesCheck.checked,
                                   networkFilesCheck.checked ? (root.selectedServer || root.networkServer) : "",
                                   networkFilesCheck.checked ? root.networkShare : "",
                                   networkFilesCheck.checked ? root.networkType : "")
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
                                   networkFilesCheck.checked,
                                   networkFilesCheck.checked ? (root.selectedServer || root.networkServer) : "",
                                   networkFilesCheck.checked ? root.networkShare : "",
                                   networkFilesCheck.checked ? root.networkType : "")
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
                root.networkServer = root.selectedServer
                root.networkShare = root.pendingShare
                root.networkType = root.pendingType
                root.scheduleSave()
            }
            root.refreshMountState()
        }
        function onNetworkShareUnmounted(mountPoint, success, message) {
            root.networkUnmounting = false
            shareMsg.type = success ? Kirigami.MessageType.Positive : Kirigami.MessageType.Error
            shareMsg.text = message
            shareMsg.visible = true
            root.refreshMountState()
        }
        function onNetworkServersChanged(servers) {
            root.discoveringServers = false
            let list = servers || []
            const current = root.currentServer()
            if (current !== "" && list.indexOf(current) < 0)
                list = [current].concat(list)
            root.networkServers = list
            const idx = list.indexOf(current)
            if (idx >= 0) {
                serverBox.currentIndex = idx
                serverBox.editText = current
                root.selectedServer = current
                root.refreshShares(current)
            } else {
                root.networkShares = []
                root.selectedServer = ""
            }
        }
        function onNetworkSharesChanged(server, shares) {
            if (root.discoveringServers)
                return
            if (server !== root.selectedServer)
                return
            root.discoveringShares = false
                            root.networkShares = shares || []
            root.refreshMountState()
            // Restaurer le partage enregistré s'il est présent.
            if (root.networkShare !== "") {
                for (let i = 0; i < root.networkShares.length; ++i) {
                    const s = root.networkShares[i]
                    if (s.share === root.networkShare
                        && (root.networkType === "" || s.type === root.networkType)) {
                        shareBox.currentIndex = i
                        break
                    }
                }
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
                onToggled: {
                    root.scheduleSave()
                    root.refreshMountState()
                }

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
                    editable: true
                    model: root.networkServers
                    onActivated: {
                        if (currentIndex >= 0 && currentIndex < root.networkServers.length) {
                            const server = root.networkServers[currentIndex]
                            root.networkServer = server
                            exeField.text = "smb://" + server + "/"
                            root.refreshShares(server)
                            root.scheduleSave()
                        }
                    }
                    onAccepted: {
                        const server = editText.trim()
                        if (server !== "") {
                            root.networkServer = server
                            exeField.text = "smb://" + server + "/"
                            root.refreshShares(server)
                            root.scheduleSave()
                        }
                    }
                }
                QQC2.BusyIndicator {
                    visible: root.discoveringServers
                    running: root.discoveringServers
                }
                QQC2.ToolButton {
                    icon.name: "view-refresh-symbolic"
                    enabled: networkFilesCheck.checked && !root.discoveringServers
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
                    displayText: root.discoveringShares ? "Recherche…"
                                 : (root.networkShares.length > 0 ? currentText
                                 : (root.selectedServer !== ""
                                    ? "Aucun partage trouvé" : "Choisir un serveur"))
                    onActivated: {
                        if (currentIndex >= 0 && currentIndex < root.networkShares.length) {
                            const s = root.networkShares[currentIndex]
                            root.networkShare = s.share
                            root.networkType = s.type
                            exeField.text = (s.type === "smb" ? "smb://" : "nfs://")
                                            + root.selectedServer
                                            + (s.share.startsWith("/") ? s.share + "/" : "/" + s.share + "/")
                            root.scheduleSave()
                            root.refreshMountState()
                        }
                    }
                }
                QQC2.ToolButton {
                    icon.name: "view-refresh-symbolic"
                    enabled: root.selectedServer !== "" && !root.discoveringShares
                    onClicked: root.refreshShares(root.selectedServer)
                }
                QQC2.Button {
                    text: root.networkShareMounting ? "Montage…" : "Monter"
                    icon.name: "drive-removable-media-symbolic"
                    enabled: shareBox.currentIndex >= 0 && !root.networkShareMounting
                             && !root.discoveringShares && !root.selectedShareMounted
                    onClicked: {
                        const idx = shareBox.currentIndex
                        if (idx < 0 || idx >= root.networkShares.length)
                            return
                        const s = root.networkShares[idx]
                        root.pendingShare = s.share
                        root.pendingType = s.type
                        root.networkShareMounting = true
                        shareMsg.visible = false
                        GameManager.mountNetworkShare(root.selectedServer, s.share, s.type,
                                                      smbUserField.text, smbPassField.text)
                    }
                }
                QQC2.Button {
                    text: root.networkUnmounting ? "Démontage…" : "Démonter"
                    icon.name: "drive-removable-media-symbolic"
                    enabled: networkFilesCheck.checked && !root.networkUnmounting
                             && root.mountedExePoint !== ""
                    onClicked: {
                        if (root.mountedExePoint === "")
                            return
                        root.networkUnmounting = true
                        shareMsg.visible = false
                        GameManager.unmountNetworkMount(root.mountedExePoint)
                    }
                }
                QQC2.BusyIndicator {
                    visible: root.networkShareMounting || root.discoveringShares
                    running: root.networkShareMounting || root.discoveringShares
                }
            }

            RowLayout {
                visible: networkFilesCheck.checked && root.networkType === "smb"
                Kirigami.FormData.label: "Identifiants SMB (optionnel) :"
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                QQC2.TextField {
                    id: smbUserField
                    Layout.fillWidth: true
                    placeholderText: "Utilisateur"
                }
                QQC2.TextField {
                    id: smbPassField
                    Layout.fillWidth: true
                    placeholderText: "Mot de passe"
                    echoMode: TextInput.Password
                }
            }

            RowLayout {
                Kirigami.FormData.label: "Exécutable (.exe) :"
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                QQC2.TextField {
                    id: exeField
                    onTextEdited: root.scheduleSave()
                    onTextChanged: root.refreshMountState()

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

            RowLayout {
                Layout.fillWidth: true
                QQC2.CheckBox {
                    id: fullscreenCheck
                    onToggled: root.scheduleSave()

                    Layout.fillWidth: true
                    text: "Démarrer en plein écran (paysage)"
                }
                InfoButton {
                    description: "Plein écran paysage : par défaut le jeu tourne dans un sway imbriqué (pacman -S sway) dont la sortie est pivotée de 90° — seul le jeu est pivoté, pas l'écran du système. Avec le pilote Wayland ci-dessous, la rotation est faite par Wine lui-même, sans sway. Sans sway ni Wayland : bureau virtuel Wine, sans rotation d'image. Le jeu démarre en fenêtré, puis le launcher le passe en plein écran via KWin (qdbus6, paquet qt6-tools)."
                }
            }

            RowLayout {
                Layout.fillWidth: true
                QQC2.CheckBox {
                    id: waylandCheck
                    onToggled: root.scheduleSave()

                    Layout.fillWidth: true
                    text: "Pilote Wayland de Wine (sans Xwayland)"
                }
                InfoButton {
                    description: "Active PROTON_ENABLE_WAYLAND. Avec le plein écran, l'image est pivotée par Wine (WINE_WAYLAND_ROTATE) : nécessite le winewayland.so modifié dans GE-Proton ; sinon pas de rotation."
                }
            }

            RowLayout {
                Layout.fillWidth: true
                QQC2.CheckBox {
                    id: touchMouseCheck
                    onToggled: root.scheduleSave()

                    enabled: waylandCheck.checked
                    Layout.fillWidth: true
                    text: "Tactile émulé en souris"
                }
                InfoButton {
                    description: "Le premier doigt déplace le curseur et clique (WINE_WAYLAND_TOUCH_MOUSE). Utile pour les jeux qui n'écoutent que la souris. Nécessite le pilote Wayland."
                }
            }

            RowLayout {
                Layout.fillWidth: true
                QQC2.Label {
                    text: "Résolution maximale vue par le jeu"
                    Layout.fillWidth: true
                }
                InfoButton {
                    description: "Plafonne la résolution d'écran annoncée à Wine (côté court, mêmes proportions : WINE_WAYLAND_MAX_HEIGHT). Les jeux qui prennent la résolution de l'écran rendent plus petit ; l'image est ensuite agrandie. Nécessite le winewayland.so modifié."
                }
            }

            QQC2.ComboBox {
                id: maxHeightBox
                readonly property var values: [0, 1080, 900, 720, 576, 480, 407]
                enabled: waylandCheck.checked
                Layout.fillWidth: true
                model: ["Aucune limite", "1080p", "900p", "720p", "576p", "480p", "407p (taille logique Plasma, 1/3)"]
                onActivated: root.scheduleSave()
            }

            RowLayout {
                Layout.fillWidth: true
                QQC2.CheckBox {
                    id: fsrCheck
                    onToggled: root.scheduleSave()

                    enabled: waylandCheck.checked
                    Layout.fillWidth: true
                    text: "Agrandissement FSR"
                }
                InfoButton {
                    description: "Si tu baisses la résolution du jeu, l'image est agrandie en FSR 1 (plus net qu'un simple étirement) : WINE_FULLSCREEN_FORCE_FSHACK + WINE_FULLSCREEN_FSR. Nécessite le win32u.so modifié et le pilote Wayland ; sans effet à la résolution native."
                }
            }

            RowLayout {
                Layout.fillWidth: true
                QQC2.CheckBox {
                    id: zinkCheck
                    Layout.fillWidth: true
                    text: "OpenGL via Zink (Vulkan)"
                    onToggled: root.scheduleSave()
                }
                InfoButton {
                    description: "Pour les jeux OpenGL : Mesa traduit OpenGL en Vulkan (MESA_LOADER_DRIVER_OVERRIDE=zink). Les jeux D3D passent déjà par DXVK/vkd3d (Vulkan) ; utile avec le pilote Wayland, qui ne gère pas OpenGL en direct."
                }
            }

            RowLayout {
                Layout.fillWidth: true
                QQC2.CheckBox {
                    id: gamepadCheck
                    enabled: fullscreenCheck.checked
                    Layout.fillWidth: true
                    text: "Manette à l'écran"
                    onToggled: root.scheduleSave()
                }
                InfoButton {
                    description: "Disponible avec le plein écran. Superpose une manette tactile (sticks, croix, ABXY, L/R/ZL/ZR, −/+) au jeu, vue par Wine comme une manette Xbox 360 (uinput) ; le bouton ⌂ ramène à l'accueil de Plasma. Nécessite l'accès à /dev/uinput (règle udev du paquet, puis redémarrage) ; layer-shell-qt est recommandé."
                }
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

            RowLayout {
                Layout.fillWidth: true
                QQC2.CheckBox {
                    id: vibrationCheck
                    enabled: fullscreenCheck.checked && gamepadCheck.checked
                    Layout.fillWidth: true
                    text: "Vibrations du jeu sur le téléphone"
                    onToggled: root.scheduleSave()
                }
                InfoButton {
                    description: "Quand le jeu fait vibrer la manette (XInput), le moteur de vibration du téléphone vibre. Le vibreur est cherché parmi les périphériques à retour de force (/dev/input/event*, hors manettes) puis les LED « vibrator » ; PHONE_HAPTICS_DEVICE=/dev/input/eventN force un périphérique. Ce qui est trouvé s'affiche dans le journal au lancement."
                }
            }

            RowLayout {
                Layout.fillWidth: true
                QQC2.Label {
                    text: "Mouvement du téléphone"
                    Layout.fillWidth: true
                }
                InfoButton {
                    description: "Lit l'accéléromètre et le gyroscope du téléphone (IIO, /sys/bus/iio/devices) et les envoie comme un stick de la manette virtuelle, qui passe après le stick tactile quand on le touche. Le sens suit la rotation du jeu. Gyroscope : la vitesse de rotation du téléphone pilote le stick droit. Inclinaison : pencher le téléphone à gauche / droite (volant) pilote l'axe X du stick gauche."
                }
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
