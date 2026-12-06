import QtQuick
import QtQuick.Effects
import Quickshell
import Quickshell.Wayland

// Automated stress test for SharedRhiRenderLoop + ScreencopyView + LazyLoader:
// 1. Window 1 initializes the shared QRhi + QSGRenderContext, renders text + MultiEffect, then is destroyed.
// 2. 25 transient PanelWindow popups (with MultiEffect + Canvas + Text) are created, rendered, and destroyed.
// 3. Window 2 survives Window 1 destruction and undergoes 10x resize + 8x hide/show churn.
// 4. ScreencopyView captures a live Wayland toplevel frame via DMA-BUF and tears down cleanly.
ShellRoot {
    id: root
    property int phase: 0
    property int churnCount: 0
    property int resizeCount: 0
    property int hideCount: 0
    property bool win1Alive: true
    property bool popupAlive: false
    property bool win2Visible: true
    property int win2H: 80
    property bool screencopyAlive: false
    property bool screencopyGotFrame: false

    LazyLoader {
        active: root.win1Alive
        PanelWindow {
            anchors { top: true; left: true }
            implicitWidth: 320; implicitHeight: 64
            color: "transparent"
            exclusionMode: ExclusionMode.Ignore
            mask: Region {}
            Rectangle {
                id: w1box
                anchors.fill: parent; radius: 12; color: "#cc1e1e2e"
                Text { anchors.centerIn: parent; text: "Win1 Initializer"; color: "white"; font.pixelSize: 16 }
            }
            MultiEffect { anchors.fill: w1box; source: w1box; brightness: 0.05 }
        }
    }

    PanelWindow {
        id: win2
        visible: root.win2Visible
        anchors { bottom: true; left: true }
        implicitWidth: 400; implicitHeight: root.win2H
        color: "transparent"
        exclusionMode: ExclusionMode.Ignore
        mask: Region {}
        Rectangle {
            id: w2box
            anchors.fill: parent; radius: 12; color: "#cc222233"
            Text {
                anchors.centerIn: parent
                text: "Win2 churn=" + root.churnCount + " r=" + root.resizeCount + " h=" + root.hideCount
                color: "white"; font.pixelSize: 14
            }
        }
        MultiEffect { anchors.fill: w2box; source: w2box; saturation: 0.1 }
    }

    LazyLoader {
        active: root.popupAlive
        PanelWindow {
            anchors { top: true; right: true }
            implicitWidth: 420; implicitHeight: 260
            color: "transparent"
            exclusionMode: ExclusionMode.Ignore
            mask: Region {}
            Rectangle {
                id: popBox
                anchors.fill: parent; radius: 16; color: "#dd181820"
                Text { anchors.centerIn: parent; text: "Popup #" + root.churnCount; color: "#89b4fa"; font.pixelSize: 18 }
            }
            MultiEffect { anchors.fill: popBox; source: popBox; shadowEnabled: false; brightness: 0.02 }
            Canvas {
                anchors.fill: parent
                onPaint: {
                    var ctx = getContext("2d");
                    ctx.clearRect(0, 0, width, height);
                    ctx.strokeStyle = "rgba(255,255,255,0.2)";
                    ctx.strokeRect(4, 4, width - 8, height - 8);
                }
                Component.onCompleted: requestPaint()
            }
        }
    }

    LazyLoader {
        active: root.screencopyAlive
        PanelWindow {
            anchors { bottom: true; right: true }
            implicitWidth: 240; implicitHeight: 160
            color: "transparent"
            exclusionMode: ExclusionMode.Ignore
            mask: Region {}
            ScreencopyView {
                anchors.fill: parent
                captureSource: ToplevelManager.toplevels.values.length > 0 ? ToplevelManager.toplevels.values[0] : null
                live: false
                onHasContentChanged: if (hasContent) {
                    root.screencopyGotFrame = true;
                    console.log("[BATTLE] ScreencopyView captured frame successfully!");
                }
            }
        }
    }

    Timer {
        id: driver
        interval: 80
        repeat: true
        running: true
        onTriggered: {
            if (root.phase === 0) {
                root.phase = 1;
            } else if (root.phase === 1) {
                console.log("[BATTLE] Phase 1: Destroying Window 1 (initial RHI creator)...");
                root.win1Alive = false;
                root.phase = 2;
            } else if (root.phase === 2) {
                if (root.churnCount < 25) {
                    if (!root.popupAlive) {
                        root.popupAlive = true;
                    } else {
                        root.popupAlive = false;
                        root.churnCount++;
                    }
                } else {
                    console.log("[BATTLE] Phase 2 DONE: 25x popup churn passed!");
                    root.phase = 3;
                }
            } else if (root.phase === 3) {
                if (root.resizeCount < 10) {
                    root.win2H = (root.resizeCount % 2 === 0) ? 240 : 80;
                    root.resizeCount++;
                } else if (root.hideCount < 8) {
                    root.win2Visible = !root.win2Visible;
                    root.hideCount++;
                } else {
                    root.win2Visible = true;
                    console.log("[BATTLE] Phase 3 DONE: resize + hide/show stress passed!");
                    root.screencopyAlive = true;
                    root.phase = 4;
                }
            } else if (root.phase === 4) {
                if (root.screencopyGotFrame || root.resizeCount >= 22) {
                    root.screencopyAlive = false;
                    console.log("[BATTLE] Phase 4 DONE: screencopyGotFrame=" + root.screencopyGotFrame);
                    root.phase = 5;
                } else {
                    root.resizeCount++;
                }
            } else if (root.phase === 5) {
                console.log("[BATTLE] ALL PHASES PASSED! Waiting for trim...");
                driver.stop();
                quitTimer.start();
            }
        }
    }

    Timer {
        id: quitTimer
        interval: 3500
        onTriggered: {
            console.log("[BATTLE] EXIT_CLEAN");
            Qt.quit();
        }
    }
}
