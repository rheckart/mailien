import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

Item {
    id: root
    property string moduleTitle: ""
    property string moduleDescription: ""

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 64, 520)
        implicitHeight: boxLayout.implicitHeight + 48
        color: theme.surfaceMuted
        border.color: theme.borderStrong
        border.width: 1
        radius: Math.min(4, theme.radius)

        // Titled-border header knockout modeled on Omamail / NsVim.
        Rectangle {
            x: 14
            y: -9
            width: titleLbl.implicitWidth + 12
            height: 18
            color: theme.background

            Label {
                id: titleLbl
                anchors.centerIn: parent
                text: root.moduleTitle
                font.pixelSize: Math.max(11, theme.textSize - 1)
                color: theme.textMuted
            }
        }

        ColumnLayout {
            id: boxLayout
            anchors.fill: parent
            anchors.margins: 24
            spacing: 12

            Label {
                Layout.fillWidth: true
                text: qsTr("%1 — Phase 2").arg(root.moduleTitle)
                font.pixelSize: theme.textSize + 4
                font.bold: true
            }

            Label {
                Layout.fillWidth: true
                text: root.moduleDescription
                wrapMode: Text.Wrap
                color: theme.textMuted
                font.pixelSize: theme.textSize
            }

            Label {
                Layout.fillWidth: true
                text: qsTr("Your Fastmail CalDAV App Password and Google OAuth client configured in Phase 1 will power this module seamlessly.")
                wrapMode: Text.Wrap
                color: theme.textFaint
                font.pixelSize: Math.max(11, theme.textSize - 1)
            }

            RowLayout {
                spacing: 8
                AccentButton {
                    text: qsTr("Back to Mail")
                    highlighted: true
                    onClicked: backend.setActiveModule(0)
                }
                AccentButton {
                    text: qsTr("Account Settings")
                    onClicked: {
                        backend.setSettingsTab(0)
                        backend.setSettingsOpen(true)
                    }
                }
            }
        }
    }
}
