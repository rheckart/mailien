import QtQuick
import QtWebEngine

Rectangle {
    id: root
    color: theme.background
    clip: true
    property string htmlContent: ""
    property bool remoteImagesAllowed: false
    property var scrollTarget: null
    property int contentHeight: 160
    property string loadedHtml: ""
    property bool loadedRemoteImagesAllowed: false
    property bool loadScheduled: false
    property int renderRecoveryAttempts: 0
    readonly property int minWebHeight: 120
    readonly property int maxWebHeight: 4800

    implicitHeight: Math.max(minWebHeight, contentHeight)

    function applyContentsHeight(h) {
        if (h > 0) {
            let clamped = Math.max(minWebHeight, Math.min(maxWebHeight, Math.ceil(h)))
            if (clamped !== root.contentHeight)
                root.contentHeight = clamped
        }
    }

    function measureDomHeight() {
        if (root.htmlContent.length === 0)
            return
        web.runJavaScript(
            "(function(){var b=document.body;if(!b)return 0;return Math.ceil(Math.max(b.scrollHeight,b.offsetHeight));})()",
            WebEngineScript.ApplicationWorld,
            function(result) {
                if (typeof result === "number" && isFinite(result) && result > 0)
                    root.applyContentsHeight(result)
            }
        )
    }

    function scheduleLoad() {
        if (root.loadScheduled)
            return
        root.loadScheduled = true
        Qt.callLater(root.loadIfNeeded)
    }

    function loadIfNeeded() {
        root.loadScheduled = false
        if (root.htmlContent.length === 0) {
            root.loadedHtml = ""
            root.loadedRemoteImagesAllowed = root.remoteImagesAllowed
            return
        }
        let htmlChanged = (root.htmlContent !== root.loadedHtml)
        let remoteChanged = (root.remoteImagesAllowed !== root.loadedRemoteImagesAllowed)
        if (!htmlChanged && !remoteChanged)
            return
        root.loadedHtml = root.htmlContent
        root.loadedRemoteImagesAllowed = root.remoteImagesAllowed
        if (htmlChanged || !root.remoteImagesAllowed)
            root.contentHeight = 160
        web.loadHtml(root.htmlContent, "about:blank")
    }

    Timer {
        id: resizeMeasureTimer
        interval: 80
        repeat: false
        onTriggered: root.measureDomHeight()
    }

    Timer {
        id: renderRecoveryTimer
        interval: 120
        repeat: false
        onTriggered: root.scheduleLoad()
    }

    onWidthChanged: {
        if (root.htmlContent.length > 0 && width > 0)
            resizeMeasureTimer.restart()
    }

    WebEngineView {
        id: web
        anchors.fill: parent
        visible: root.htmlContent.length > 0
        profile: backend.webProfile
        backgroundColor: Qt.rgba(theme.background.r, theme.background.g, theme.background.b, 1.0)
        settings.javascriptEnabled: false
        settings.pluginsEnabled: false
        settings.localContentCanAccessRemoteUrls: false
        settings.localContentCanAccessFileUrls: false
        settings.autoLoadImages: true
        settings.showScrollBars: (web.contentsSize.height > web.height + 2)
                                 || (web.contentsSize.width > web.width + 2)

        onLoadingChanged: function(info) {
            if (info.status === WebEngineView.LoadSucceededStatus) {
                root.renderRecoveryAttempts = 0
                if (web.contentsSize.height > 0)
                    root.applyContentsHeight(web.contentsSize.height)
                root.measureDomHeight()
            }
        }
        onContentsSizeChanged: {
            if (web.contentsSize.height > 0)
                root.applyContentsHeight(web.contentsSize.height)
        }
        onRenderProcessTerminated: function(terminationStatus, exitCode) {
            if (root.htmlContent.length > 0 && root.renderRecoveryAttempts < 2) {
                root.renderRecoveryAttempts += 1
                root.loadedHtml = ""
                renderRecoveryTimer.restart()
            }
        }
        onNavigationRequested: function(request) {
            let urlStr = request.url.toString()
            let lower = urlStr.toLowerCase()
            // Allow internal HTML document loads (loadHtml uses data:/about:)
            // and same-document anchor jumps (#section -> about:blank#section).
            if (lower.startsWith("data:") || lower.startsWith("about:") || lower.startsWith("qrc:")) {
                request.accept()
                return
            }

            // Never navigate the embedded email viewer away to external URLs.
            request.reject()

            let isUserAction = (request.navigationType === WebEngineNavigationRequest.LinkClickedNavigation)
                               || (request.navigationType === WebEngineNavigationRequest.FormSubmittedNavigation)
            if (isUserAction
                && (lower.startsWith("http://") || lower.startsWith("https://") || lower.startsWith("mailto:"))) {
                backend.openExternalLink(urlStr)
            }
        }
        onNewWindowRequested: function(request) {
            // Links and HTML CTA buttons with target="_blank" (or Ctrl/middle-click)
            // emit newWindowRequested instead of navigationRequested in QtWebEngine.
            let urlStr = request.requestedUrl.toString()
            let lower = urlStr.toLowerCase()
            if (request.userInitiated
                && (lower.startsWith("http://") || lower.startsWith("https://") || lower.startsWith("mailto:"))) {
                backend.openExternalLink(urlStr)
            }
        }

        Component.onCompleted: root.scheduleLoad()
    }

    // Intercept vertical wheel/trackpad scrolling above WebEngineView so scrolling
    // anywhere over an email scrolls the outer ReaderPane Flickable instead of
    // being swallowed by Chromium. MouseArea with acceptedButtons: Qt.NoButton and
    // hoverEnabled: false lets clicks, hover cursors, and text selection pass through.
    MouseArea {
        id: wheelCatcher
        objectName: "webWheelCatcher"
        anchors.fill: parent
        z: 10
        acceptedButtons: Qt.NoButton
        hoverEnabled: false
        propagateComposedEvents: true

        onWheel: function(wheel) {
            if (wheel.modifiers !== Qt.NoModifier) {
                wheel.accepted = false
                return
            }
            let dx = wheel.pixelDelta.x !== 0 ? wheel.pixelDelta.x : wheel.angleDelta.x
            let rawDy = wheel.pixelDelta.y !== 0 ? wheel.pixelDelta.y : wheel.angleDelta.y
            if (Math.abs(dx) > Math.abs(rawDy) && web.contentsSize.width > web.width + 2) {
                wheel.accepted = false
                return
            }
            let dy = wheel.pixelDelta.y !== 0
                     ? wheel.pixelDelta.y * 1.6
                     : (wheel.angleDelta.y / 120.0) * 180.0
            if (dy === 0) {
                wheel.accepted = false
                return
            }
            // For extraordinarily long emails capped at maxWebHeight, let WebEngineView
            // scroll internally until it hits its top/bottom edge, then chain to ReaderPane.
            let overflowY = web.contentsSize.height - web.height
            if (overflowY > 2) {
                let scrollingDown = dy < 0
                let canScrollWebDown = (web.scrollPosition.y + web.height) < (web.contentsSize.height - 2)
                let canScrollWebUp = web.scrollPosition.y > 1
                if ((scrollingDown && canScrollWebDown) || (!scrollingDown && canScrollWebUp)) {
                    wheel.accepted = false
                    return
                }
            }
            if (root.scrollTarget && typeof root.scrollTarget.scrollByY === "function") {
                root.scrollTarget.scrollByY(-dy)
                wheel.accepted = true
            } else {
                wheel.accepted = false
            }
        }
    }

    onHtmlContentChanged: root.scheduleLoad()
    onRemoteImagesAllowedChanged: root.scheduleLoad()
}
