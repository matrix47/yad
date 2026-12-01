import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Dialogs
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.kcmutils as KCM

KCM.SimpleKCM {
    property alias cfg_configPath: pathField.text
    property alias cfg_dashboardHeight: heightSpin.value
    property alias cfg_preferredWidth: widthSpin.value
    property alias cfg_pixelScale: scaleSpin.value
    property alias cfg_localSensors: localCheck.checked

    Kirigami.FormLayout {
        RowLayout {
            Kirigami.FormData.label: i18n("Dashboard config:")
            QQC2.TextField {
                id: pathField
                Layout.fillWidth: true
                Layout.minimumWidth: Kirigami.Units.gridUnit * 16
                placeholderText: "~/.config/G19Daemon/dashboard.json"
            }
            QQC2.Button {
                icon.name: "document-open"
                onClicked: fileDialog.open()
            }
        }
        QQC2.SpinBox {
            id: heightSpin
            Kirigami.FormData.label: i18n("Height:")
            from: 16
            to: 4096
            editable: true
            textFromValue: (v) => i18n("%1 px", v)
            valueFromText: (t) => parseInt(t) || value
        }
        QQC2.SpinBox {
            id: widthSpin
            Kirigami.FormData.label: i18n("Width (horizontal panel, desktop):")
            from: 16
            to: 4096
            editable: true
            textFromValue: (v) => i18n("%1 px", v)
            valueFromText: (t) => parseInt(t) || value
        }
        QQC2.SpinBox {
            id: scaleSpin
            Kirigami.FormData.label: i18n("Pixel scale:")
            from: 1
            to: 8
            editable: true
            textFromValue: (v) => v + "×"
            valueFromText: (t) => parseInt(t) || value
        }
        QQC2.CheckBox {
            id: localCheck
            text: i18n("Read this machine's /proc and NVML")
        }
        QQC2.Label {
            Layout.maximumWidth: Kirigami.Units.gridUnit * 24
            wrapMode: Text.WordWrap
            font: Kirigami.Theme.smallFont
            opacity: 0.7
            text: i18n("In a vertical panel the width follows the panel and the height is fixed. When the applet is shorter than the height, the bottom of the dashboard is cut off. The config file is reloaded when it changes.")
        }
    }

    FileDialog {
        id: fileDialog
        nameFilters: [i18n("JSON files (*.json)"), i18n("All files (*)")]
        onAccepted: pathField.text = decodeURIComponent(selectedFile.toString().replace(/^file:\/\//, ""))
    }
}
