pragma ComponentBehavior: Bound
// Placeholder for the ribbon. The real ribbon is generated from the shared UI manifest (ADR-0019) in a later work package; until then it
// offers the manifest's commands that the shell carries out itself, cut, copy and paste (engine protocol §14.3, §14.5).
import QtQuick
import QtQuick.Controls
import Bayan.Desktop

Rectangle {
    id: ribbon

    required property DocumentSession session

    implicitHeight: 112
    color: Theme.ribbon

    Accessible.role: Accessible.ToolBar
    Accessible.name: qsTr("Ribbon")

    Column {
        anchors.fill: parent
        anchors.margins: 8
        spacing: 8

        TabBar {
            id: tabs

            background: null

            Repeater {
                model: [qsTr("Home"), qsTr("Insert"), qsTr("Layout"), qsTr("References"), qsTr("Review"), qsTr("View")]

                TabButton {
                    required property string modelData

                    text: modelData
                    width: implicitWidth
                }
            }
        }

        Row {
            spacing: 16

            // The manifest's commands with a shell_action that the shell knows, with the engine's labels shown as plain text (threat T18).
            // A click does not take the keyboard focus, so the document keeps its caret and selection; Tab still reaches the buttons.
            Row {
                objectName: "clipboardGroup"
                spacing: 4
                Accessible.role: Accessible.Grouping
                Accessible.name: qsTr("Clipboard")

                Repeater {
                    model: ribbon.session.shellCommands

                    ToolButton {
                        id: commandButton

                        required property var modelData

                        objectName: "command " + commandButton.modelData.id
                        text: commandButton.modelData.label
                        enabled: ribbon.session.status === DocumentSession.Status.Ready
                        focusPolicy: Qt.TabFocus
                        Accessible.name: commandButton.modelData.label
                        // The command's shortcuts as the engine writes them for the platform ("Ctrl+C", "⌘C"), which the shell never
                        // builds: screen readers read them as the button's description, and they show while the pointer rests on the
                        // button or the keyboard focus is on it.
                        Accessible.description: commandButton.modelData.shortcuts
                        onClicked: ribbon.session.carryOut(commandButton.modelData.id)

                        contentItem: Label {
                            text: commandButton.text
                            textFormat: Text.PlainText
                            color: Theme.text
                            opacity: commandButton.enabled ? 1 : 0.5
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                        }

                        ToolTip {
                            id: shortcutTip

                            objectName: "shortcuts"
                            text: commandButton.modelData.shortcuts
                            visible: (commandButton.hovered || commandButton.visualFocus) && shortcutTip.text !== ""
                            delay: Application.styleHints.mousePressAndHoldInterval

                            contentItem: Label {
                                text: shortcutTip.text
                                textFormat: Text.PlainText
                                color: shortcutTip.palette.toolTipText
                            }
                        }
                    }
                }
            }

            Label {
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("Ribbon placeholder: the other commands arrive with the shared UI manifest.")
                textFormat: Text.PlainText
                color: Theme.mutedText
                leftPadding: 8
            }
        }
    }

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: Theme.ribbonBorder
    }
}
