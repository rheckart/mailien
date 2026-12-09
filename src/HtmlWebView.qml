import QtQuick
import QtWebEngine

Item {
    id: root
    property string htmlContent: ""
    property int contentHeight: 240

    implicitHeight: Math.max(180, contentHeight)

    WebEngineView {
        id: web
        anchors.fill: parent
        visible: root.htmlContent.length > 0
        profile: backend.webProfile
        backgroundColor: theme.background
        settings.javascriptEnabled: false
        settings.pluginsEnabled: false
        settings.localContentCanAccessRemoteUrls: false
        settings.localContentCanAccessFileUrls: false
        settings.autoLoadImages: true

        onLoadingChanged: function(info) {
            if (info.status === WebEngineView.LoadSucceededStatus && web.contentsSize.height > 0) {
                root.contentHeight = Math.max(180, Math.min(4800, Math.ceil(web.contentsSize.height) + 16))
            }
        }
        onContentsSizeChanged: {
            if (web.contentsSize.height > 0)
                root.contentHeight = Math.max(180, Math.min(4800, Math.ceil(web.contentsSize.height) + 16))
        }
        onNavigationRequested: function(request) {
            if (request.navigationType === WebEngineNavigationRequest.LinkClickedNavigation) {
                request.reject()
                backend.openExternalLink(request.url.toString())
            }
        }

        Component.onCompleted: {
            if (root.htmlContent.length > 0)
                web.loadHtml(root.htmlContent, "about:blank")
        }
    }

    onHtmlContentChanged: {
        root.contentHeight = 240
        if (root.htmlContent.length > 0)
            web.loadHtml(root.htmlContent, "about:blank")
    }
}
