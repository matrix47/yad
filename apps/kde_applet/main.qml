import QtQuick
import QtQuick.Layouts
import org.kde.plasma.core as PlasmaCore
import org.kde.plasma.plasmoid

PlasmoidItem {
    id: root

    readonly property var cfg: Plasmoid.configuration
    readonly property bool verticalPanel: Plasmoid.formFactor === PlasmaCore.Types.Vertical
    readonly property bool horizontalPanel: Plasmoid.formFactor === PlasmaCore.Types.Horizontal
    // Logical pixels the dashboard occupies (config pixels times the pixel scale).
    readonly property int dashHeight: cfg.dashboardHeight * cfg.pixelScale
    readonly property int dashWidth: cfg.preferredWidth * cfg.pixelScale
    // The YadView inside fullRepresentation (a component, so its ids are not visible here).
    property var view: null

    preferredRepresentation: fullRepresentation
    // Use the whole panel thickness instead of the panel's per-applet margins.
    Plasmoid.constraintHints: Plasmoid.CanFillArea
    Plasmoid.backgroundHints: (verticalPanel || horizontalPanel)
        ? PlasmaCore.Types.NoBackground
        : (PlasmaCore.Types.DefaultBackground | PlasmaCore.Types.ConfigurableBackground)

    toolTipMainText: Plasmoid.title
    toolTipSubText: view ? view.error : ""

    Plasmoid.contextualActions: [
        PlasmaCore.Action {
            text: i18n("Next Page")
            icon.name: "go-next"
            enabled: !!view && view.pageCount > 1
            onTriggered: if (view) view.nextPage()
        },
        PlasmaCore.Action {
            text: i18n("Previous Page")
            icon.name: "go-previous"
            enabled: !!view && view.pageCount > 1
            onTriggered: if (view) view.prevPage()
        },
        PlasmaCore.Action {
            text: i18n("Reload Dashboard Config")
            icon.name: "view-refresh"
            onTriggered: if (view) view.reload()
        }
    ]

    fullRepresentation: Item {
        // Vertical panel: the panel sets the width, the height is fixed by the config.
        // Horizontal panel: the width is fixed by the config, the panel sets the height
        // (a thinner panel crops the bottom of the dashboard).
        // Desktop: preferred size from the config, freely resizable.
        Layout.minimumWidth: root.horizontalPanel ? root.dashWidth : (root.verticalPanel ? 0 : 16)
        Layout.preferredWidth: root.verticalPanel ? -1 : root.dashWidth
        Layout.maximumWidth: root.horizontalPanel ? root.dashWidth : Infinity
        Layout.minimumHeight: root.verticalPanel ? root.dashHeight : (root.horizontalPanel ? 0 : 16)
        Layout.preferredHeight: root.horizontalPanel ? -1 : root.dashHeight
        Layout.maximumHeight: root.verticalPanel ? root.dashHeight : Infinity
        Layout.fillWidth: root.verticalPanel
        Layout.fillHeight: root.horizontalPanel

        YadView {
            id: view
            anchors.fill: parent
            clip: true
            configPath: root.cfg.configPath
            renderHeight: root.cfg.dashboardHeight
            pixelScale: root.cfg.pixelScale
            localSensors: root.cfg.localSensors
            Component.onCompleted: root.view = view
            Component.onDestruction: if (root.view === view) root.view = null
        }
    }
}
