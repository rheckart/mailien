import QtQuick
import QtWebEngine

Item {
    id: root
    property string htmlContent: ""
    property int contentHeight: 220

    implicitHeight: Math.max(120, contentHeight)

    WebEngineView {
        id: web
        anchors.fill: parent
        profile: backend.webProfile
        backgroundColor: theme.background
        settings.javascriptEnabled: false
        settings.pluginsEnabled: false
        settings.localContentCanAccessRemoteUrls: false
        settings.localContentCanAccessFileUrls: false
        settings.autoLoadImages: true

        onHtmlChanged: reloadTimer.restart()
        onLoadingChanged: function(info) {
            if (info.status === WebEngineView.LoadSucceededStatus) {
                if (web.contentsSize.height > 0)
                    root.contentHeight = Math.ceil(web.contentsSize.height) + 8
            }
        }
        onContentsSizeChanged: {
            if (web.contentsSize.height > 0)
                root.contentHeight = Math.ceil(web.contentsSize.height) + 8
        }
        onNavigationRequested: function(request) {
            if (request.navigationType === WebEngineNavigationRequest.LinkClickedNavigation) {
                request.reject()
                backend.openExternalLink(request.url.toString())
            }
        }

        Component.onCompleted: web.loadHtml(root.htmlContent, "about:blank")
    }

    Timer {
        id: reloadTimer
        interval: 20
        onTriggered: web.loadHtml(root.htmlContent, "about:blank")
    }

    onHtmlContentChanged: web.loadHtml(root.htmlContent, "about:blank")
}
