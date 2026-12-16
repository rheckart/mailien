import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

Popup {
    id: root
    objectName: "labelPicker"
    property bool rightToLeft: false

    anchors.centerIn: Overlay.overlay
    width: 340
    height: 380
    modal: true
    focus: true
    padding: 16

    Overlay.modal: Rectangle {
        color: theme.light ? Qt.rgba(0, 0, 0, 0.30) : Qt.rgba(0, 0, 0, 0.58)
    }

    background: Rectangle {
        color: theme.background
        border.color: theme.borderStrong
        border.width: 1
        radius: theme.radius
    }

    onOpened: {
        filterField.text = ""
        backend.setLabelPickerFilter("")
        filterField.forceActiveFocus()
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 10
        LayoutMirroring.enabled: root.rightToLeft
        LayoutMirroring.childrenInherit: true

        Label {
            text: backend.hasMultiSelection
                  ? qsTr("Labels (%1 selected)").arg(backend.selectedThreadCount)
                  : qsTr("Labels")
            font.bold: true
            font.pixelSize: theme.textSize + 2
        }

        FlatTextField {
            id: filterField
            objectName: "labelFilterField"
            Layout.fillWidth: true
            clearable: true
            placeholderText: qsTr("Filter labels...")
            onTextChanged: backend.setLabelPickerFilter(text)
        }

        Item {
            Layout.fillWidth: true
            Layout.fillHeight: true

            ListView {
                id: labelPickerList
                anchors.fill: parent
                clip: true
                model: backend.labelPickerModel
                spacing: 2
                boundsBehavior: Flickable.StopAtBounds
                maximumFlickVelocity: 5000
                flickDeceleration: 1800

                FastWheelHandler {
                    flickable: labelPickerList
                    wheelStep: 150
                    touchpadScale: 1.5
                }

                ScrollBar.vertical: ThemedScrollBar {
                    id: labelPickerScrollBar
                }

            delegate: Rectangle {
                id: itemRow
                required property string remoteId
                required property string fullPath
                required property string labelColor
                required property bool checked
                required property int checkState

                width: ListView.view.width
                height: 34
                radius: Math.min(4, theme.radius)
                color: hoverMouse.containsMouse ? theme.surfaceRaised : "transparent"

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 8
                    anchors.rightMargin: labelPickerScrollBar.overflows ? 14 : 8
                    spacing: 8

                    CheckBox {
                        id: labelCheckBox
                        tristate: false
                        checkState: itemRow.checkState
                        focusPolicy: Qt.NoFocus
                        onClicked: {
                            backend.toggleLabelOnSelected(itemRow.remoteId)
                            labelCheckBox.checkState = Qt.binding(function() { return itemRow.checkState })
                        }
                    }

                    Rectangle {
                        Layout.preferredWidth: 8
                        Layout.preferredHeight: 8
                        radius: 4
                        color: itemRow.labelColor.length > 0 ? itemRow.labelColor : theme.accent
                    }

                    Label {
                        Layout.fillWidth: true
                        text: itemRow.fullPath
                        elide: Text.ElideRight
                    }
                }

                MouseArea {
                    id: hoverMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    onClicked: backend.toggleLabelOnSelected(itemRow.remoteId)
                }
            }
            }

            ScrollEdgeFades {
                anchors.fill: labelPickerList
                target: labelPickerList
                fadeColor: theme.background
            }
        }

        Label {
            visible: backend.selectedThreadId.length === 0
                     || (backend.hasMultiSelection && !backend.selectedThreadsSameAccount)
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            text: (backend.hasMultiSelection && !backend.selectedThreadsSameAccount)
                  ? qsTr("Select conversations from one account to edit labels")
                  : qsTr("Select a conversation first.")
            color: theme.textFaint
            horizontalAlignment: Text.AlignHCenter
        }

        RowLayout {
            Layout.fillWidth: true
            Item { Layout.fillWidth: true }
            AccentButton {
                text: qsTr("Done")
                highlighted: true
                onClicked: root.close()
            }
        }
    }
}
