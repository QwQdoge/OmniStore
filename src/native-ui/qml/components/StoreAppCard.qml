pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import MeoUI 1.0
import OmniStore.Native 1.0 as Store

MeoCard {
    id: root
    required property var app
    property bool prominent: false
    signal detailsRequested(var app)

    type: "filled"
    interactive: true
    padding: 0
    implicitHeight: prominent ? 286 * MeoTheme.globalScale : 224 * MeoTheme.globalScale
    onClicked: root.detailsRequested(root.app)

    function appName() { return String(app.name || app.id || qsTr("Unknown app")) }
    function sourceName() { return String(app.primary_source || app.source || qsTr("Native")) }
    function versionText() { return String(app.version || "") }
    function coverSource() {
        const shots = app.screenshots || []
        if (shots.length > 0 && String(shots[0]).length > 0)
            return String(shots[0])
        return ""
    }
    function iconSource() {
        return backend.resolveIconSource(String(app.icon || ""))
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: root.prominent ? 170 * MeoTheme.globalScale : 112 * MeoTheme.globalScale
            clip: true

            MeoShape {
                anchors.fill: parent
                type: "rect"
                color: MeoTheme.secondaryContainer
            }

            Image {
                id: coverImage
                anchors.fill: parent
                source: root.coverSource()
                asynchronous: true
                cache: true
                fillMode: Image.PreserveAspectCrop
                visible: source.toString().length > 0 && status === Image.Ready
            }

            MeoShape {
                anchors.centerIn: parent
                visible: !coverImage.visible && iconImage.visible
                width: root.prominent ? 72 * MeoTheme.globalScale : 56 * MeoTheme.globalScale
                height: width
                type: "squircle"
                radius: 20 * MeoTheme.globalScale
                color: MeoTheme.surfaceContainerLowest
                clip: true

                Image {
                    id: iconImage
                    anchors.fill: parent
                    anchors.margins: 10 * MeoTheme.globalScale
                    source: root.iconSource()
                    asynchronous: true
                    cache: true
                    fillMode: Image.PreserveAspectFit
                    visible: source.toString().length > 0 && status === Image.Ready
                }
            }

            MeoIcon {
                anchors.centerIn: parent
                visible: !coverImage.visible && !iconImage.visible
                icon: root.app.installed ? "check_circle" : "apps"
                size: root.prominent ? 54 * MeoTheme.globalScale : 38 * MeoTheme.globalScale
                color: MeoTheme.contentOnSecondaryContainer
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: 16 * MeoTheme.globalScale
            Layout.rightMargin: 16 * MeoTheme.globalScale
            Layout.topMargin: 12 * MeoTheme.globalScale
            Layout.bottomMargin: 14 * MeoTheme.globalScale
            spacing: 4 * MeoTheme.globalScale

            RowLayout {
                Layout.fillWidth: true
                spacing: 8 * MeoTheme.globalScale

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 1 * MeoTheme.globalScale
                    MeoText {
                        Layout.fillWidth: true
                        text: root.appName()
                        typeRole: "title"
                        typeSize: root.prominent ? "medium" : "small"
                        emphasized: true
                        color: MeoTheme.contentOnSurface
                        elide: Text.ElideRight
                    }
                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 8 * MeoTheme.globalScale
                        MeoText {
                            Layout.fillWidth: true
                            text: root.sourceName() + (root.versionText().length > 0 ? " · " + root.versionText() : "")
                            typeRole: "label"
                            typeSize: "small"
                            color: MeoTheme.primary
                            elide: Text.ElideRight
                        }
                        Store.SourceBadge { source: root.sourceName() }
                    }
                }

                MeoIcon {
                    visible: !!root.app.installed
                    icon: "check_circle"
                    size: 20 * MeoTheme.globalScale
                    color: MeoTheme.primary
                }
            }

            MeoText {
                Layout.fillWidth: true
                visible: String(root.app.description || "").length > 0
                text: String(root.app.description || "")
                typeRole: "body"
                typeSize: "small"
                color: MeoTheme.contentOnSurfaceVariant
                maximumLineCount: root.prominent ? 2 : 1
                elide: Text.ElideRight
                wrapMode: Text.WordWrap
            }
        }
    }
}
