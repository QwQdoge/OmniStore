pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import MeoUI 1.0
import OmniStore.Native 1.0 as Store

Item {
    id: root
    signal detailsRequested(var app)
    property string filterText: ""
    property string selectedSource: "all"
    property string sortMode: "name" // "name" | "size"
    readonly property bool usageAvailable: backend.installedUsage.schema === "org.meo.omnistore.installed-usage"

    function formatBytes(bytes) {
        const units = ["B", "KiB", "MiB", "GiB", "TiB", "PiB"]
        let value = Number(bytes)
        let unit = 0
        while (value >= 1024 && unit < units.length - 1) {
            value /= 1024
            ++unit
        }
        return value.toLocaleString(Qt.locale(), "f", unit === 0 ? 0 : 1) + " " + units[unit]
    }

    function sizeBytesFor(app) {
        if (!app)
            return 0
        const direct = Number(app.disk_size || 0)
        if (Number.isFinite(direct) && direct > 0)
            return direct
        const raw = String(app.installed_size || "").trim()
        const match = /^([0-9]+(?:\.[0-9]+)?)\s*([KMGTP]?i?B)$/i.exec(raw)
        if (!match)
            return 0
        const amount = Number(match[1])
        const unit = match[2].toUpperCase()
        if (unit === "KB" || unit === "KIB") return amount * 1024
        if (unit === "MB" || unit === "MIB") return amount * 1024 * 1024
        if (unit === "GB" || unit === "GIB") return amount * 1024 * 1024 * 1024
        if (unit === "TB" || unit === "TIB") return amount * 1024 * 1024 * 1024 * 1024
        return amount
    }

    function appSourceLabel(app) {
        return String((app && (app.primary_source || app.source)) || qsTr("Other"))
    }

    readonly property var sourceFilters: {
        const counts = {}
        const list = backend.installedApps || []
        for (let i = 0; i < list.length; ++i) {
            const src = appSourceLabel(list[i])
            counts[src] = (counts[src] || 0) + 1
        }
        const entries = [{ "id": "all", "label": qsTr("All (%1)").arg(list.length) }]
        const names = Object.keys(counts).sort()
        for (let i = 0; i < names.length; ++i)
            entries.push({ "id": names[i], "label": qsTr("%1 (%2)").arg(names[i]).arg(counts[names[i]]) })
        return entries
    }

    readonly property var filteredApps: {
        const list = backend.installedApps || []
        const query = root.filterText.trim().toLocaleLowerCase()
        const srcFilter = root.selectedSource
        const out = []
        for (let i = 0; i < list.length; ++i) {
            const app = list[i]
            if (srcFilter !== "all" && appSourceLabel(app) !== srcFilter)
                continue
            if (query.length > 0) {
                const haystack = [
                    String(app.name || ""),
                    String(app.id || ""),
                    String(app.description || ""),
                    appSourceLabel(app)
                ].join(" ").toLocaleLowerCase()
                if (haystack.indexOf(query) < 0)
                    continue
            }
            out.push(app)
        }
        if (root.sortMode === "size") {
            out.sort(function(a, b) {
                const diff = root.sizeBytesFor(b) - root.sizeBytesFor(a)
                if (diff !== 0) return diff
                return String(a.name || a.id || "").localeCompare(String(b.name || b.id || ""))
            })
        } else {
            out.sort(function(a, b) {
                return String(a.name || a.id || "").localeCompare(String(b.name || b.id || ""))
            })
        }
        return out
    }

    Component.onCompleted: {
        if (backend.installedApps.length === 0)
            backend.loadInstalled(false)
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 28 * MeoTheme.globalScale
        spacing: 14 * MeoTheme.globalScale

        RowLayout {
            Layout.fillWidth: true
            Store.PageHeading {
                Layout.fillWidth: true
                title: qsTr("Installed")
                subtitle: qsTr("Manage installed applications across your enabled sources.")
                icon: "apps"
            }
            MeoButton {
                text: qsTr("Rescan")
                type: "tonal"
                icon.name: "refresh"
                enabled: !backend.busy
                onClicked: backend.loadInstalled(true)
            }
        }

        Store.ListSkeleton {
            Layout.fillWidth: true
            active: backend.busyOperation === "installed" && backend.installedApps.length === 0
            rows: 5
        }

        MeoProgressBar {
            Layout.fillWidth: true
            visible: backend.busyOperation === "installed" && backend.installedApps.length > 0
            indeterminate: true
        }

        MeoCard {
            Layout.fillWidth: true
            type: "filled"
            padding: 16 * MeoTheme.globalScale
            Accessible.role: Accessible.Pane
            Accessible.name: qsTr("Installed app usage")

            ColumnLayout {
                width: parent.width
                spacing: 4 * MeoTheme.globalScale
                MeoText {
                    Layout.fillWidth: true
                    text: root.usageAvailable
                        ? qsTr("%1 installed apps · %2 known size · %3 sources")
                            .arg(backend.installedUsage.applicationCount)
                            .arg(root.formatBytes(backend.installedUsage.knownSizeBytes))
                            .arg(backend.installedUsage.sources.length)
                        : (backend.busy ? qsTr("Loading installed app usage…") : qsTr("Usage information is unavailable"))
                    typeRole: "title"
                    typeSize: "small"
                    wrapMode: Text.WordWrap
                }
                MeoText {
                    Layout.fillWidth: true
                    visible: root.usageAvailable
                    text: qsTr("Source-reported app sizes; %1 apps have no size metadata.")
                        .arg(backend.installedUsage.unknownSizeCount || 0)
                    typeRole: "body"
                    typeSize: "small"
                    color: MeoTheme.contentOnSurfaceVariant
                    wrapMode: Text.WordWrap
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            visible: backend.installedApps.length > 0
            spacing: 10 * MeoTheme.globalScale

            MeoTextField {
                id: filterField
                Layout.fillWidth: true
                placeholder: qsTr("Filter installed apps by name, package, or description")
                leadingIcon: "search"
                text: root.filterText
                onTextChanged: root.filterText = text
            }

            MeoSegmentedButtons {
                model: [qsTr("Name"), qsTr("Size")]
                currentIndex: root.sortMode === "size" ? 1 : 0
                onSelected: function(index) {
                    root.sortMode = index === 1 ? "size" : "name"
                }
            }
        }

        Flow {
            Layout.fillWidth: true
            visible: backend.installedApps.length > 0 && root.sourceFilters.length > 2
            spacing: 8 * MeoTheme.globalScale

            Repeater {
                model: root.sourceFilters
                delegate: MeoFilterChip {
                    required property var modelData
                    label: modelData.label
                    selected: root.selectedSource === modelData.id
                    onClicked: root.selectedSource = modelData.id
                }
            }
        }

        Store.LoadStateBanner {
            Layout.fillWidth: true
            hasData: backend.installedApps.length > 0
            onRetryRequested: backend.loadInstalled(true)
        }

        ListView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.filteredApps.length > 0
            clip: true
            spacing: 8 * MeoTheme.globalScale
            model: root.filteredApps
            boundsBehavior: Flickable.StopAtBounds

            delegate: Store.AppRow {
                required property var modelData
                width: ListView.view.width
                app: modelData
                installedContext: true
                onDetailsRequested: function(app) { root.detailsRequested(app) }
            }
        }

        MeoEmptyState {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: backend.installedApps.length > 0 && root.filteredApps.length === 0
            icon: "filter_list_off"
            title: qsTr("No matching installed apps")
            description: qsTr("Try a different search term or reset the source filter.")
            actionText: qsTr("Clear filters")
            onActionClicked: {
                filterField.text = ""
                root.filterText = ""
                root.selectedSource = "all"
            }
        }

        MeoEmptyState {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: backend.installedApps.length === 0 && !backend.busy
            icon: "inventory_2"
            title: qsTr("No managed apps found")
            description: qsTr("Refresh after enabling a source, or install an app from Search.")
        }
    }
}
