import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Dialogs

ApplicationWindow {
    id: win
    width: 1180
    height: 700
    minimumWidth: 960
    minimumHeight: 600
    visible: true
    title: "The Last Guardian"
    color: theme.bg

    property bool advOpen: false

    QtObject {
        id: theme
        readonly property color bg: "#121213"
        readonly property color panel: "#18181a"
        readonly property color raised: "#242427"
        readonly property color line: "#2b2b2f"
        readonly property color text: "#ecebe6"
        readonly property color dim: "#9a9892"
        readonly property color faint: "#64625e"
        readonly property color accent: "#d9c9a3"
        readonly property color paper: "#c8c0a4"
        readonly property color ink: "#2b2238"
    }

    Shortcut { sequence: "Esc"; onActivated: win.advOpen = false }

    // ---------- building blocks ----------

    // a row of choices for one setting: options and value come from the launcher
    component Seg: Rectangle {
        id: seg
        property string key
        property var opts: launcher.options(key)
        property int current: Math.max(0, opts.findIndex(o => o[0] === String(launcher.value(key))))
        implicitHeight: 34
        radius: 8
        color: theme.bg
        border.color: activeFocus ? theme.accent : theme.line
        activeFocusOnTab: true
        // an option may carry [value, label, usable, why not]: a greyed one (its files missing) is skipped and says why on hover
        function usable(i) { return i >= 0 && i < opts.length && (opts[i].length < 3 || opts[i][2]) }
        function pick(i) { if (!usable(i) || !enabled) return; current = i; launcher.setValue(key, opts[i][0]) }
        function step(d) { for (let i = current + d; i >= 0 && i < opts.length; i += d) { if (usable(i)) { pick(i); return } } }
        // re-read when a setting it depends on changes (the anti-aliasing choices follow the upscaler)
        function refresh() { opts = launcher.options(key); current = Math.max(0, opts.findIndex(o => o[0] === String(launcher.value(key)))) }
        Connections { target: launcher; function onRevisionChanged() { seg.refresh() } }
        opacity: enabled ? 1 : 0.4
        Behavior on opacity { NumberAnimation { duration: 150 } }
        Keys.onLeftPressed: step(-1)
        Keys.onRightPressed: step(1)
        Rectangle {
            y: 3
            height: seg.height - 6
            width: (seg.width - 6) / Math.max(1, seg.opts.length)
            x: 3 + seg.current * width
            radius: 6
            color: theme.raised
            border.color: theme.line
            Behavior on x { NumberAnimation { duration: 170; easing.type: Easing.OutCubic } }
        }
        Row {
            anchors.fill: parent
            anchors.margins: 3
            Repeater {
                model: seg.opts
                delegate: Item {
                    id: cell
                    required property int index
                    required property var modelData
                    width: (seg.width - 6) / seg.opts.length
                    height: seg.height - 6
                    readonly property bool usable: cell.modelData.length < 3 || cell.modelData[2]
                    Text {
                        anchors.centerIn: parent
                        text: cell.modelData[1]
                        font.pixelSize: 13
                        color: cell.index === seg.current ? theme.text : theme.dim
                        opacity: cell.usable ? 1 : 0.35
                        font.strikeout: !cell.usable
                        Behavior on color { ColorAnimation { duration: 120 } }
                    }
                    MouseArea {
                        id: cellMouse
                        anchors.fill: parent
                        hoverEnabled: !cell.usable
                        cursorShape: cell.usable ? Qt.PointingHandCursor : Qt.ForbiddenCursor
                        onClicked: { seg.pick(cell.index); seg.forceActiveFocus() }
                    }
                    ToolTip.visible: !cell.usable && cellMouse.containsMouse && cell.modelData.length > 3
                    ToolTip.text: cell.modelData.length > 3 ? cell.modelData[3] : ""
                    ToolTip.delay: 300
                }
            }
        }
    }

    // a drop-down list for one setting
    component Pick: ComboBox {
        id: cb
        property string key
        property var opts: { launcher.revision; return launcher.options(key) }   // re-read when a setting it depends on changes
        model: opts.map(o => o[1])
        currentIndex: { launcher.revision; return Math.max(0, opts.findIndex(o => o[0] === String(launcher.value(key)))) }
        onActivated: (i) => launcher.setValue(key, opts[i][0])
        implicitHeight: 34
        font.pixelSize: 13
        background: Rectangle {
            radius: 8
            color: theme.bg
            border.color: cb.activeFocus || cb.hovered ? theme.accent : theme.line
            Behavior on border.color { ColorAnimation { duration: 120 } }
        }
        contentItem: Text {
            leftPadding: 12
            rightPadding: 28
            text: cb.displayText
            color: theme.text
            font: cb.font
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }
        indicator: Text {
            text: "▾"
            color: theme.dim
            font.pixelSize: 12
            anchors.right: parent.right
            anchors.rightMargin: 12
            anchors.verticalCenter: parent.verticalCenter
        }
        popup: Popup {
            y: cb.height + 4
            width: cb.width
            padding: 4
            implicitHeight: Math.min(contentItem.implicitHeight + 8, 320)
            background: Rectangle { radius: 8; color: theme.raised; border.color: theme.line }
            contentItem: ListView {
                clip: true
                implicitHeight: contentHeight
                model: cb.popup.visible ? cb.delegateModel : null
                currentIndex: cb.highlightedIndex
                ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
            }
            enter: Transition { NumberAnimation { property: "opacity"; from: 0; to: 1; duration: 120 } }
        }
        delegate: ItemDelegate {
            id: d
            required property int index
            required property string modelData
            width: cb.width - 8
            height: 32
            highlighted: cb.highlightedIndex === d.index
            contentItem: Text {
                text: d.modelData
                color: d.index === cb.currentIndex ? theme.accent : theme.text
                font.pixelSize: 13
                elide: Text.ElideRight
                verticalAlignment: Text.AlignVCenter
            }
            background: Rectangle { radius: 6; color: d.highlighted ? theme.line : "transparent" }
        }
    }

    // an on/off setting
    component Toggle: Switch {
        id: sw
        property string key
        checked: key !== "" && launcher.value(key) === true
        onToggled: if (key !== "") launcher.setValue(key, checked)
        implicitHeight: 34
        indicator: Rectangle {
            implicitWidth: 40
            implicitHeight: 22
            x: sw.width - width
            y: (sw.height - height) / 2
            radius: 11
            color: sw.checked ? theme.accent : theme.bg
            border.color: sw.checked || sw.activeFocus ? theme.accent : theme.line
            Behavior on color { ColorAnimation { duration: 150 } }
            Rectangle {
                width: 16; height: 16; radius: 8
                y: 3
                x: sw.checked ? parent.width - width - 3 : 3
                color: sw.checked ? theme.bg : theme.dim
                Behavior on x { NumberAnimation { duration: 150; easing.type: Easing.OutCubic } }
            }
        }
        contentItem: Text {
            text: sw.text
            color: theme.dim
            font.pixelSize: 13
            verticalAlignment: Text.AlignVCenter
            rightPadding: 50
        }
    }

    // a number setting
    component Level: RowLayout {
        id: lv
        property string key
        property real from: 0
        property real to: 1
        property real step: 0.1
        property string unit: ""
        property int decimals: 1
        spacing: 10
        Slider {
            id: sl
            Layout.fillWidth: true
            implicitHeight: 34
            from: lv.from; to: lv.to; stepSize: lv.step
            value: Number(launcher.value(lv.key))
            onMoved: launcher.setValue(lv.key, value)
            background: Rectangle {
                x: sl.leftPadding
                y: sl.topPadding + sl.availableHeight / 2 - 2
                width: sl.availableWidth
                height: 4
                radius: 2
                color: theme.line
                Rectangle { width: sl.visualPosition * parent.width; height: 4; radius: 2; color: theme.accent }
            }
            handle: Rectangle {
                x: sl.leftPadding + sl.visualPosition * (sl.availableWidth - width)
                y: sl.topPadding + sl.availableHeight / 2 - 8
                width: 16; height: 16; radius: 8
                color: theme.text
                border.color: sl.activeFocus ? theme.accent : "transparent"
                border.width: 2
            }
        }
        Text { text: sl.value.toFixed(lv.decimals) + lv.unit; color: theme.dim; font.pixelSize: 12; Layout.preferredWidth: 38; horizontalAlignment: Text.AlignRight }
    }

    component SettingRow: Item {
        id: row
        property string label
        property bool last: false
        default property alias content: slot.data
        Layout.fillWidth: true
        implicitHeight: 54
        Text {
            text: row.label
            color: theme.dim
            font.pixelSize: 13
            width: 116
            elide: Text.ElideRight
            anchors.verticalCenter: parent.verticalCenter
        }
        Item {
            id: slot
            anchors.left: parent.left
            anchors.leftMargin: 124
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            height: childrenRect.height
        }
        Rectangle { visible: !row.last; anchors.bottom: parent.bottom; width: parent.width; height: 1; color: theme.line }
    }

    component Ghost: Button {
        id: gb
        implicitHeight: 32
        contentItem: Text { text: gb.text; color: theme.text; font.pixelSize: 12; horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
        background: Rectangle { radius: 8; color: gb.hovered ? theme.raised : "transparent"; border.color: gb.activeFocus ? theme.accent : theme.line }
    }

    FolderDialog {
        id: folderDialog
        title: "The game folder (CUSA03627, with eboot.bin)"
        onAccepted: { launcher.setGameFolder(selectedFolder); gameDirText.text = launcher.value("game_dir") }
    }
    FolderDialog {
        id: updateDialog
        title: "The update 01.03 folder (with trico_bootp.psarc)"
        onAccepted: launcher.chooseUpdateFolder(selectedFolder)
    }
    Connections {   // after a merge from the update folder, the game folder is the base folder: show its path
        target: launcher
        function onValuesChanged() { gameDirText.text = launcher.value("game_dir") }
    }

    // asked before anything moves: the merge changes the player's folders
    // once, for players who had the Classic Engine picked (marked as shown when it opens)
    Popup {
        id: classicNotice
        modal: true
        anchors.centerIn: Overlay.overlay
        width: 520
        padding: 24
        background: Rectangle { radius: 12; color: theme.panel; border.color: theme.line }
        Overlay.modal: Rectangle { color: "#99000000" }
        Component.onCompleted: if (launcher.classicNotice !== "") open()
        onOpened: launcher.classicNoticeSeen()
        ColumnLayout {
            anchors.fill: parent
            spacing: 14
            Text { text: "Arico Engine"; color: theme.text; font.pixelSize: 17; font.weight: Font.Medium }
            Text { Layout.fillWidth: true; wrapMode: Text.Wrap; color: theme.dim; font.pixelSize: 12; lineHeight: 1.2; text: launcher.classicNotice }
            Ghost { text: "OK"; Layout.alignment: Qt.AlignRight; onClicked: classicNotice.close() }
        }
    }

    Popup {
        id: mergeConfirm
        readonly property var offer: launcher.mergeOffer
        modal: true
        anchors.centerIn: Overlay.overlay
        width: 520
        padding: 24
        background: Rectangle { radius: 12; color: theme.panel; border.color: theme.line }
        Overlay.modal: Rectangle { color: "#99000000" }
        ColumnLayout {
            anchors.fill: parent
            spacing: 14
            Text { text: "Merge update 01.03 into the game?"; color: theme.text; font.pixelSize: 17; font.weight: Font.Medium }
            Text {
                Layout.fillWidth: true; wrapMode: Text.Wrap; color: theme.dim; font.pixelSize: 12; lineHeight: 1.2
                text: !mergeConfirm.offer.found ? "" :
                      "The update's " + mergeConfirm.offer.files + " files (" + mergeConfirm.offer.size + ") "
                      + (mergeConfirm.offer.sameDrive ? "move" : "are copied") + " from\n" + mergeConfirm.offer.update
                      + "\ninto\n" + mergeConfirm.offer.base + "\n\n"
                      + "The game files they replace (the old eboot.bin and system files) are kept in\n" + mergeConfirm.offer.backup
                      + "\n\nThe emptied update folder is removed. The game folder is then a merged dump, as the port needs."
            }
            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: 6
                spacing: 10
                Item { Layout.fillWidth: true }
                Ghost { text: "Cancel"; onClicked: mergeConfirm.close() }
                Button {
                    id: mergeGo
                    text: "Merge"
                    implicitHeight: 32; implicitWidth: 96
                    contentItem: Text { text: mergeGo.text; color: theme.bg; font.pixelSize: 12; font.weight: Font.Medium
                                        horizontalAlignment: Text.AlignHCenter; verticalAlignment: Text.AlignVCenter }
                    background: Rectangle { radius: 8; color: mergeGo.hovered ? Qt.lighter(theme.accent, 1.07) : theme.accent }
                    onClicked: { mergeConfirm.close(); launcher.mergeUpdate() }
                }
            }
        }
    }

    // ---------- the window ----------

    RowLayout {
        anchors.fill: parent
        spacing: 0

        // the art: the game's loading engravings on their paper, read from the player's own game (gameart.py); nothing ships
        Rectangle {
            id: art
            Layout.fillWidth: true
            Layout.fillHeight: true
            color: theme.paper
            clip: true

            // The game's loading screen ("ContinueLoading", OverlayScreen_TickBody in the game's code), redone here:
            // the pictures in a shuffled order (a new shuffle never starts with the one on screen), each on screen 8 - c s
            // (c random in -1.5..1.5), the next one fading in over it linearly in 2 s while both keep moving; about half
            // stand still, the others take one of six moves driven by p = t / 8 (rotate, zoom, pan; constants from the code).
            property var pics: launcher.pictures
            property var papers: launcher.papers
            property var order: []
            property int pos: -1
            property bool useA: true
            readonly property real fadeS: 2.0

            function rnd() { return 2 * Math.random() - 1 }          // -1..1, as the game's rand() use
            function shuffled(keepFirst) {
                var o = []
                for (var i = 0; i < pics.length; i++) o.push(i)
                if (keepFirst >= 0) { o[keepFirst] = 0; o[0] = keepFirst }
                for (var j = keepFirst >= 0 ? 1 : 0; j < o.length; j++) {
                    var lo = keepFirst >= 0 ? 1 : 0
                    var k = lo + Math.floor(Math.random() * (o.length - lo))
                    var t = o[j]; o[j] = o[k]; o[k] = t
                }
                return o
            }
            function next() {
                if (pics.length === 0) return
                var first = pos < 0
                if (first) { order = shuffled(-1); pos = 0 }
                else if (pos + 1 >= order.length) { order = shuffled(order[pos]); pos = order.length > 1 ? 1 : 0 }
                else pos++
                var index = order[pos]
                var incoming = useA ? plateA : plateB, outgoing = useA ? plateB : plateA
                useA = !useA
                incoming.show(pics[index], papers[index] || theme.paper, first, outgoing)
            }
            onPicsChanged: { pos = -1; plateA.stop(); plateB.stop(); next() }

            component Plate: Item {
                id: plate
                width: 1920; height: 1080
                opacity: 0
                property real p: 0                  // t / 8
                property real life: 8
                property int mode: -1
                property real r0: 0
                property real r1: 0
                property real k: 0.1
                property color paper: theme.paper
                property Item under: null           // the picture this one fades in over (hidden once the fade is done)
                property bool pending: false
                property bool first: false

                function show(src, paperColor, isFirst, previous) {
                    stop()
                    var c = 1.5 * art.rnd()
                    life = 8 - c
                    r0 = art.rnd(); r1 = art.rnd()
                    mode = Math.floor(6 * r0)
                    k = 2 * Math.random() - 1; if (Math.abs(k) < 0.1) k = 0.1
                    paper = paperColor; under = previous; first = isFirst
                    z = 2; if (previous) previous.z = 1
                    pending = true; picture.source = src
                    if (picture.status === Image.Ready) start()
                }
                function start() {
                    pending = false; p = 0
                    opacity = first ? 1 : 0
                    if (!first) fadeIn.restart()
                    move.duration = life * 1000; move.to = life / 8; move.restart()
                    handOver.interval = (life - art.fadeS) * 1000; handOver.restart()
                }
                function stop() { fadeIn.stop(); move.stop(); handOver.stop(); opacity = 0; pending = false }

                // the moves, in the 1920x1080 screen space; points the code gives from the centre (y up) converted to it
                readonly property real angle: mode === 0 ? -5 + 10 * p
                                             : mode === 1 ? (1 - 2 * p) * 5
                                             : mode === 2 ? 5 * p - 4
                                             : mode === 3 ? 5
                                             : mode === 4 ? (r0 - 0.5) * 60 + (-5 * k + 15 * k * p) : 0
                readonly property point pivot: mode === 0 ? Qt.point(0, 0) : mode === 2 ? Qt.point(1520, 700) : Qt.point(960, 540)
                readonly property real zoom: mode === 1 ? 1.2 - 0.2 * p
                                            : mode === 2 ? 1.3 - 0.2 * p
                                            : mode === 3 ? 1.1
                                            : mode === 4 ? 1.2 - 0.2 * p
                                            : mode === 5 ? (k <= 0 ? 1 + 0.3 * k - 0.3 * k * p : 1 + 0.5 * k * p) : 1
                readonly property point zoomAt: mode === 5 ? Qt.point(r0 * 1920, Math.abs(r1) * 1080) : Qt.point(960, 540)
                readonly property real pan: mode === 3 ? 500 * p - 250 : mode === 4 ? (r1 < 0 ? -1 : 1) * (500 * p - 250) : 0

                transform: [
                    Translate { y: plate.pan },
                    Rotation { origin.x: plate.pivot.x; origin.y: plate.pivot.y; angle: plate.angle },
                    Scale { origin.x: plate.zoomAt.x; origin.y: plate.zoomAt.y; xScale: plate.zoom; yScale: plate.zoom }
                ]
                Rectangle {   // the game's paper around the picture (its top-left colour), moving with it
                    x: -2 * 1920; y: -2 * 1080; width: 5 * 1920; height: 5 * 1080; color: plate.paper
                }
                Image {
                    id: picture
                    anchors.fill: parent
                    sourceSize.width: 1920
                    asynchronous: true; smooth: true; mipmap: true
                    onStatusChanged: if (status === Image.Ready && plate.pending) plate.start()
                }
                NumberAnimation { id: fadeIn; target: plate; property: "opacity"; from: 0; to: 1; duration: art.fadeS * 1000
                                  onFinished: if (plate.under) plate.under.stop() }
                NumberAnimation { id: move; target: plate; property: "p"; from: 0 }
                Timer { id: handOver; onTriggered: art.next() }
            }

            Item {   // the game's 1920x1080 screen, scaled to the panel above the title
                id: screen1080
                width: 1920; height: 1080
                readonly property real fit: Math.min(art.width / 1920, (art.height - 120) / 1080)
                x: (art.width - 1920) / 2; y: (art.height - 120 - 1080) / 2
                scale: fit
                Plate { id: plateA }
                Plate { id: plateB }
            }
            Image {   // the loading screen's vignette (holemask_op_cl, mirrored into the four corners)
                anchors.fill: parent
                source: launcher.mask
                visible: source != ""
                fillMode: Image.Stretch
                smooth: true
            }

            Column {
                anchors.left: parent.left
                anchors.bottom: parent.bottom
                anchors.margins: 40
                spacing: 10
                // over the vignette's dark corner the title is white, as in the game; on plain paper it is ink
                readonly property bool dark: launcher.mask !== ""
                readonly property color fg: dark ? "#ecebe6" : theme.ink
                Image {
                    visible: launcher.logo !== ""
                    source: parent.dark ? launcher.logo : launcher.logoInk
                    width: 420; height: 420 * implicitHeight / Math.max(1, implicitWidth)
                    fillMode: Image.PreserveAspectFit; smooth: true; mipmap: true
                }
                Text {   // no game folder yet: the title as text (the logo is the game's own picture)
                    visible: launcher.logo === ""
                    text: "The Last Guardian"; color: parent.fg
                    font.family: typeof titleFont !== "undefined" ? titleFont : "Georgia"
                    font.pixelSize: 58; font.weight: Font.Light; font.letterSpacing: 0.5
                }
                Text { text: launcher.value("last_save"); color: parent.fg; opacity: 0.75; font.pixelSize: 14 }
            }
        }

        Rectangle { Layout.fillHeight: true; Layout.preferredWidth: 1; color: theme.line }

        // the settings
        Rectangle {
            Layout.preferredWidth: 410
            Layout.fillHeight: true
            color: theme.panel

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 28
                anchors.topMargin: 20
                spacing: 0

                Item {
                    id: stage
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    clip: true

                    // main page
                    Flickable {
                        id: mainPage
                        width: stage.width
                        height: stage.height
                        x: win.advOpen ? -stage.width : 0
                        opacity: win.advOpen ? 0 : 1
                        Behavior on x { NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }
                        Behavior on opacity { NumberAnimation { duration: 200 } }
                        contentHeight: mainCol.implicitHeight
                        boundsBehavior: Flickable.StopAtBounds
                        clip: true
                        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

                        ColumnLayout {
                            id: mainCol
                            width: mainPage.width
                            spacing: 0

                            SettingRow { label: "Display"; Seg { width: parent.width; key: "display_mode" } }
                            SettingRow { label: "Resolution"; Pick { width: parent.width; key: "resolution" } }
                            // Resolution on Custom: the player's own width x height, stored as soon as it is a usable size
                            SettingRow {
                                label: "Custom size"
                                visible: { launcher.revision; return launcher.value("resolution") === "custom" }
                                onVisibleChanged: if (visible) sizeField.text = launcher.value("custom_size")
                                TextField {
                                    id: sizeField
                                    width: 130
                                    height: 34
                                    text: launcher.value("custom_size")
                                    color: theme.text
                                    font.pixelSize: 13
                                    leftPadding: 12
                                    verticalAlignment: TextInput.AlignVCenter
                                    selectByMouse: true
                                    background: Rectangle { radius: 8; color: theme.bg; border.color: sizeField.activeFocus ? theme.accent : theme.line }
                                    onTextEdited: launcher.setValue("custom_size", text)
                                }
                                Text {
                                    anchors.left: sizeField.right
                                    anchors.leftMargin: 10
                                    anchors.right: parent.right
                                    height: 34
                                    verticalAlignment: Text.AlignVCenter
                                    text: launcher.usableSize(sizeField.text) ? "Experimental" : "Not possible"
                                    color: theme.dim
                                    font.pixelSize: 12
                                    elide: Text.ElideRight
                                }
                            }
                            SettingRow { label: "Frame rate"; Seg { width: parent.width; key: "frame_rate" } }
                            // the plain anti-aliasing (SMAA / TAA): off and greyed while an upscaler runs, the upscaler is the AA then
                            SettingRow { label: "Anti-aliasing"; Seg { width: parent.width; key: "aa"; enabled: upSeg.kind === "off" } }
                            // DLSS / FSR: the game draws at the quality's size and the upscaler brings it to the output (DLAA / FSR AA: same size, AA only)
                            SettingRow {
                                label: "Upscaler"
                                Seg {
                                    id: upSeg
                                    width: parent.width
                                    key: "upscaler"
                                    readonly property string kind: opts.length ? opts[current][0] : "off"
                                }
                            }
                            SettingRow {
                                visible: upSeg.kind !== "off"
                                label: upSeg.kind === "dlss" ? "DLSS quality" : "FSR quality"
                                Pick { width: parent.width; key: "preset" }
                            }
                            // one made-up image between two game frames (DLSS: NVIDIA RTX 40 or newer); the game turns it off at 30 FPS
                            SettingRow {
                                label: "Frame generation"
                                Seg { width: parent.width; key: "frame_generation"; enabled: launcher.revision >= 0 && String(launcher.value("frame_rate")) !== "30" }
                            }
                            // NVIDIA Reflex: the game waits so it does not run ahead of the GPU (less input delay); on in any case
                            // while DLSS frame generation runs, which needs it. Shared with the in-game menu (tlg.ini nvidia_reflex).
                            SettingRow {
                                label: "NVIDIA Reflex"
                                Seg { width: parent.width; key: "nvidia_reflex" }
                            }
                            SettingRow { label: "Language"; Pick { width: parent.width; key: "game_language" } }

                            Item {
                                id: advRow
                                Layout.fillWidth: true
                                implicitHeight: 54
                                activeFocusOnTab: true
                                Keys.onReturnPressed: win.advOpen = true
                                Keys.onSpacePressed: win.advOpen = true
                                Keys.onRightPressed: win.advOpen = true
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.leftMargin: -10
                                    anchors.rightMargin: -10
                                    anchors.topMargin: 6
                                    anchors.bottomMargin: 6
                                    radius: 8
                                    color: advMouse.containsMouse ? theme.raised : "transparent"
                                    border.color: advRow.activeFocus ? theme.accent : "transparent"
                                    Behavior on color { ColorAnimation { duration: 120 } }
                                }
                                Text { text: "Advanced settings"; color: theme.text; font.pixelSize: 13; anchors.verticalCenter: parent.verticalCenter }
                                Text { text: "›"; color: theme.dim; font.pixelSize: 22; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter }
                                MouseArea { id: advMouse; anchors.fill: parent; hoverEnabled: true; cursorShape: Qt.PointingHandCursor; onClicked: win.advOpen = true }
                                Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: theme.line }
                            }

                            SettingRow {
                                label: "Developer tools"
                                last: !devSwitch.checked
                                Toggle { id: devSwitch; objectName: "devSwitch"; width: parent.width; key: "" }
                            }

                            Item {
                                Layout.fillWidth: true
                                Layout.preferredHeight: devSwitch.checked ? devCol.implicitHeight + 12 : 0
                                Behavior on Layout.preferredHeight { NumberAnimation { duration: 220; easing.type: Easing.OutCubic } }
                                clip: true
                                opacity: devSwitch.checked ? 1 : 0
                                Behavior on opacity { NumberAnimation { duration: 200 } }
                                Rectangle {
                                    anchors.fill: parent
                                    anchors.topMargin: 10
                                    radius: 10
                                    color: theme.bg
                                    border.color: theme.line
                                }
                                ColumnLayout {
                                    id: devCol
                                    x: 14
                                    y: 14
                                    width: parent.width - 28
                                    spacing: 0
                                    SettingRow { label: "Start point"; Pick { width: parent.width; key: "start_point" } }
                                    SettingRow { label: "Advanced logging"; Toggle { width: parent.width; key: "debug_logging" } }
                                    RowLayout {
                                        Layout.fillWidth: true
                                        Layout.topMargin: 10
                                        Layout.bottomMargin: 8
                                        spacing: 8
                                        Ghost { text: "Last log"; Layout.fillWidth: true; onClicked: launcher.openLastLog() }
                                        Ghost { text: "Log folder"; Layout.fillWidth: true; onClicked: launcher.openLogs() }
                                        Ghost { text: "User folder"; Layout.fillWidth: true; onClicked: launcher.openUserFolder() }
                                    }
                                }
                            }
                        }
                    }

                    // advanced settings page
                    Flickable {
                        id: advPage
                        width: stage.width
                        height: stage.height
                        x: win.advOpen ? 0 : stage.width
                        opacity: win.advOpen ? 1 : 0
                        Behavior on x { NumberAnimation { duration: 260; easing.type: Easing.OutCubic } }
                        Behavior on opacity { NumberAnimation { duration: 200 } }
                        contentHeight: advCol.implicitHeight
                        boundsBehavior: Flickable.StopAtBounds
                        clip: true
                        ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }

                        ColumnLayout {
                            id: advCol
                            width: advPage.width
                            spacing: 0

                            Item {
                                Layout.fillWidth: true
                                implicitHeight: 54
                                Row {
                                    anchors.verticalCenter: parent.verticalCenter
                                    spacing: 10
                                    Text { text: "‹"; color: theme.dim; font.pixelSize: 22; anchors.verticalCenter: parent.verticalCenter }
                                    Text { text: "Advanced settings"; color: theme.text; font.pixelSize: 15; anchors.verticalCenter: parent.verticalCenter }
                                }
                                MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: win.advOpen = false }
                                Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: theme.line }
                            }
                            SettingRow { label: "Graphics card"; Pick { width: parent.width; key: "gpu_id" } }
                            // shadows and textures together (tlg.ini); Custom shows when the in-game menu changed one of them
                            SettingRow { label: "Graphics quality"; Seg { width: parent.width; key: "graphics_quality" } }
                            // how the engine spreads its work, by the graphics card or by hand (tlg.ini engine_preset, from the next start)
                            SettingRow { label: "Engine mode"; Pick { width: parent.width; key: "engine_preset" } }
                            SettingRow { label: "Shadow resolution"; Seg { width: parent.width; key: "shadow_scale" } }
                            SettingRow { label: "Texture filtering"; Seg { width: parent.width; key: "aniso" } }
                            SettingRow { label: "VSync"; Toggle { width: parent.width; key: "vsync" } }
                            // HDR10 output (tlg.ini hdr): used only while Windows HDR is on for the screen; the game reads it at start
                            SettingRow { label: "HDR"; Toggle { width: parent.width; key: "hdr" } }
                            SettingRow { label: "Show FPS"; Toggle { width: parent.width; key: "show_fps" } }
                            SettingRow { label: "Skip intro logos"; Toggle { width: parent.width; key: "skip_logos" } }
                            // the loading screen closes once all is loaded, its artwork and fades run faster (TLG_FAST_LOADING); off = the game's own times
                            SettingRow { label: "Fast loading"; Toggle { width: parent.width; key: "fast_loading" } }
                            SettingRow { label: "Mouse speed"; Level { width: parent.width; key: "mouse_sensitivity"; from: 0.1; to: 5; step: 0.05; decimals: 2 } }
                            SettingRow { label: "Stick dead zone"; Level { width: parent.width; key: "stick_deadzone"; from: 0; to: 40; step: 1; decimals: 0; unit: " %" } }
                            SettingRow { label: "Rumble"; Toggle { width: parent.width; key: "rumble" } }
                            SettingRow {
                                label: "Game folder"
                                last: true
                                RowLayout {
                                    width: parent.width
                                    spacing: 8
                                    Text { id: gameDirText; text: launcher.value("game_dir"); color: theme.dim; font.pixelSize: 11; elide: Text.ElideLeft; Layout.fillWidth: true }
                                    Ghost { text: "Browse"; onClicked: folderDialog.open() }
                                }
                            }
                        }
                    }
                }

                // what is wrong with the game folder, with the fix (game_check.py); errors keep Play off
                Rectangle {
                    Layout.fillWidth: true
                    Layout.topMargin: 12
                    visible: launcher.problems.length > 0
                    implicitHeight: problemList.implicitHeight + 24
                    radius: 8
                    color: theme.raised
                    border.color: launcher.hasErrors ? "#7a4a40" : "#6b5a36"
                    ColumnLayout {
                        id: problemList
                        anchors.fill: parent
                        anchors.margins: 12
                        spacing: 10
                        Repeater {
                            model: launcher.problems.slice(0, 3)
                            delegate: RowLayout {
                                required property var modelData
                                Layout.fillWidth: true
                                spacing: 10
                                Rectangle {
                                    Layout.alignment: Qt.AlignTop
                                    Layout.topMargin: 5
                                    width: 7; height: 7; radius: 4
                                    color: modelData.level === "error" ? "#e0866f" : "#d9b36a"
                                }
                                ColumnLayout {
                                    Layout.fillWidth: true
                                    spacing: 3
                                    Text { text: modelData.title; color: theme.text; font.pixelSize: 13; font.weight: Font.Medium
                                           Layout.fillWidth: true; wrapMode: Text.Wrap }
                                    Text { text: modelData.fix; color: theme.dim; font.pixelSize: 11; lineHeight: 1.15
                                           Layout.fillWidth: true; wrapMode: Text.Wrap }
                                }
                            }
                        }
                        Text {
                            visible: launcher.problems.length > 3
                            text: "+ " + (launcher.problems.length - 3) + " more"
                            color: theme.faint; font.pixelSize: 11
                        }
                        // the update in its own folder: merge it into the game (game_merge.py), or point at the missing half
                        ColumnLayout {
                            readonly property var offer: launcher.mergeOffer
                            visible: offer.found !== undefined
                            Layout.fillWidth: true
                            spacing: 8
                            Text {
                                visible: parent.offer.found === true
                                Layout.fillWidth: true; wrapMode: Text.Wrap
                                color: theme.dim; font.pixelSize: 11
                                text: !parent.offer.found ? "" :
                                      "Update found: " + parent.offer.update + " (" + parent.offer.files + " files, " + parent.offer.size + "). "
                                      + (!parent.offer.enough ? "There is not enough free space on the game drive to copy it."
                                         : parent.offer.sameDrive ? "Merging moves it into the game folder: it takes a moment."
                                         : "It is on another drive: merging copies it into the game folder.")
                            }
                            Ghost {
                                visible: parent.offer.found === true && parent.offer.enough === true
                                text: "Merge the update"
                                enabled: !launcher.busy
                                onClicked: mergeConfirm.open()
                            }
                            Ghost {
                                visible: parent.offer.found === false && parent.offer.need === "update"
                                text: "Choose the update folder…"
                                onClicked: updateDialog.open()
                            }
                            Ghost {
                                visible: parent.offer.found === false && parent.offer.need === "base"
                                text: "Choose the game folder…"
                                onClicked: folderDialog.open()
                            }
                        }
                    }
                }

                Button {
                    id: play
                    Layout.fillWidth: true
                    Layout.topMargin: 16
                    implicitHeight: 54
                    enabled: !launcher.busy && !launcher.hasErrors
                    text: launcher.busy ? (launcher.status === "Playing" ? "Playing" : "Starting…") : "Play"
                    focus: true
                    contentItem: Text {
                        text: play.text
                        color: theme.bg
                        font.pixelSize: 17
                        font.weight: Font.Medium
                        font.letterSpacing: 1
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    background: Rectangle {
                        radius: 10
                        opacity: play.enabled ? 1 : 0.55
                        color: play.down ? Qt.darker(theme.accent, 1.15) : (play.hovered || play.activeFocus ? Qt.lighter(theme.accent, 1.07) : theme.accent)
                        Behavior on color { ColorAnimation { duration: 120 } }
                    }
                    onClicked: launcher.play()
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.topMargin: 12
                    Text { objectName: "statusText"; text: launcher.status; color: launcher.status === "Ready" ? theme.faint : theme.accent; font.pixelSize: 11; Layout.fillWidth: true; elide: Text.ElideRight
                           Layout.minimumWidth: 0 }
                    Text { text: "Tricks and cheats: in game"; color: theme.faint; font.pixelSize: 11 }
                }
            }
        }
    }
}
