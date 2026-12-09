#include "tray_service.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDBusAbstractAdaptor>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QList>
#include <QPixmap>
#include <QStringList>
#include <QVariantMap>
#include <QtEndian>

#include <mutex>

// D-Bus wire types for org.kde.StatusNotifierItem and com.canonical.dbusmenu.
struct TrayIconImage {
    int width = 0;
    int height = 0;
    QByteArray data;
};
using TrayIconImageList = QList<TrayIconImage>;

struct TrayToolTip {
    QString iconName;
    TrayIconImageList iconPixmap;
    QString title;
    QString subTitle;
};

struct DBusMenuItem {
    int id = 0;
    QVariantMap properties;
};
using DBusMenuItemList = QList<DBusMenuItem>;

struct DBusMenuItemKeys {
    int id = 0;
    QStringList properties;
};
using DBusMenuItemKeysList = QList<DBusMenuItemKeys>;

struct DBusMenuLayoutItem {
    int id = 0;
    QVariantMap properties;
    QList<DBusMenuLayoutItem> children;
};

struct DBusMenuEvent {
    int id = 0;
    QString eventId;
    QDBusVariant data;
    uint timestamp = 0;
};
using DBusMenuEventList = QList<DBusMenuEvent>;

Q_DECLARE_METATYPE(TrayIconImage)
Q_DECLARE_METATYPE(TrayIconImageList)
Q_DECLARE_METATYPE(TrayToolTip)
Q_DECLARE_METATYPE(DBusMenuItem)
Q_DECLARE_METATYPE(DBusMenuItemList)
Q_DECLARE_METATYPE(DBusMenuItemKeys)
Q_DECLARE_METATYPE(DBusMenuItemKeysList)
Q_DECLARE_METATYPE(DBusMenuLayoutItem)
Q_DECLARE_METATYPE(DBusMenuEvent)
Q_DECLARE_METATYPE(DBusMenuEventList)

QDBusArgument &operator<<(QDBusArgument &arg, const TrayIconImage &img) {
    arg.beginStructure();
    arg << img.width << img.height << img.data;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, TrayIconImage &img) {
    arg.beginStructure();
    arg >> img.width >> img.height >> img.data;
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const TrayToolTip &tip) {
    arg.beginStructure();
    arg << tip.iconName << tip.iconPixmap << tip.title << tip.subTitle;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, TrayToolTip &tip) {
    arg.beginStructure();
    arg >> tip.iconName >> tip.iconPixmap >> tip.title >> tip.subTitle;
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const DBusMenuItem &item) {
    arg.beginStructure();
    arg << item.id << item.properties;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, DBusMenuItem &item) {
    arg.beginStructure();
    arg >> item.id >> item.properties;
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const DBusMenuItemKeys &keys) {
    arg.beginStructure();
    arg << keys.id << keys.properties;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, DBusMenuItemKeys &keys) {
    arg.beginStructure();
    arg >> keys.id >> keys.properties;
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const DBusMenuLayoutItem &item) {
    arg.beginStructure();
    arg << item.id << item.properties;
    arg.beginArray(QMetaType::fromType<QDBusVariant>());
    for (const DBusMenuLayoutItem &child : item.children)
        arg << QDBusVariant(QVariant::fromValue(child));
    arg.endArray();
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, DBusMenuLayoutItem &item) {
    arg.beginStructure();
    arg >> item.id >> item.properties;
    item.children.clear();
    arg.beginArray();
    while (!arg.atEnd()) {
        QDBusVariant variant;
        arg >> variant;
        item.children.append(qdbus_cast<DBusMenuLayoutItem>(variant.variant()));
    }
    arg.endArray();
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const DBusMenuEvent &ev) {
    arg.beginStructure();
    arg << ev.id << ev.eventId << ev.data << ev.timestamp;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, DBusMenuEvent &ev) {
    arg.beginStructure();
    arg >> ev.id >> ev.eventId >> ev.data >> ev.timestamp;
    arg.endStructure();
    return arg;
}

namespace {

constexpr const char *kWatcherService = "org.kde.StatusNotifierWatcher";
constexpr const char *kWatcherPath = "/StatusNotifierWatcher";
constexpr const char *kWatcherInterface = "org.kde.StatusNotifierWatcher";
constexpr const char *kSniPath = "/StatusNotifierItem";
constexpr const char *kMenuPath = "/MenuBar";

enum MenuItemId {
    RootItemId = 0,
    OpenItemId = 1,
    ComposeItemId = 2,
    SyncItemId = 3,
    QuitItemId = 4,
};

void registerTrayDBusTypes() {
    static std::once_flag once;
    std::call_once(once, [] {
        qDBusRegisterMetaType<TrayIconImage>();
        qDBusRegisterMetaType<TrayIconImageList>();
        qDBusRegisterMetaType<TrayToolTip>();
        qDBusRegisterMetaType<DBusMenuItem>();
        qDBusRegisterMetaType<DBusMenuItemList>();
        qDBusRegisterMetaType<DBusMenuItemKeys>();
        qDBusRegisterMetaType<DBusMenuItemKeysList>();
        qDBusRegisterMetaType<DBusMenuLayoutItem>();
        qDBusRegisterMetaType<DBusMenuEvent>();
        qDBusRegisterMetaType<DBusMenuEventList>();
        qDBusRegisterMetaType<QList<int>>();
    });
}

TrayIconImageList renderIconPixmaps() {
    TrayIconImageList images;
    if (!qobject_cast<QGuiApplication *>(QCoreApplication::instance()))
        return images;

    const QIcon icon = QIcon::fromTheme(QStringLiteral("mailien"),
                                        QIcon(QStringLiteral(":/mailien.svg")));
    if (icon.isNull())
        return images;

    for (const int size : {22, 48}) {
        const QPixmap pixmap = icon.pixmap(size, size);
        if (pixmap.isNull())
            continue;
        const QImage img = pixmap.toImage().convertToFormat(QImage::Format_ARGB32);
        if (img.isNull())
            continue;
        QByteArray bytes(img.width() * img.height() * 4, Qt::Uninitialized);
        auto *dst = reinterpret_cast<quint32 *>(bytes.data());
        for (int y = 0; y < img.height(); ++y) {
            const auto *src = reinterpret_cast<const quint32 *>(img.constScanLine(y));
            for (int x = 0; x < img.width(); ++x)
                dst[y * img.width() + x] = qToBigEndian(src[x]);
        }
        images.append(TrayIconImage{img.width(), img.height(), bytes});
    }
    return images;
}

QVariantMap rawMenuProperties(int id) {
    switch (id) {
    case RootItemId:
        return {{QStringLiteral("children-display"), QStringLiteral("submenu")}};
    case OpenItemId:
        return {
            {QStringLiteral("label"), QStringLiteral("Open Mailien")},
            {QStringLiteral("enabled"), true},
            {QStringLiteral("visible"), true},
        };
    case ComposeItemId:
        return {
            {QStringLiteral("label"), QStringLiteral("New Message")},
            {QStringLiteral("enabled"), true},
            {QStringLiteral("visible"), true},
        };
    case SyncItemId:
        return {
            {QStringLiteral("label"), QStringLiteral("Sync Now")},
            {QStringLiteral("enabled"), true},
            {QStringLiteral("visible"), true},
        };
    case QuitItemId:
        return {
            {QStringLiteral("label"), QStringLiteral("Quit")},
            {QStringLiteral("enabled"), true},
            {QStringLiteral("visible"), true},
        };
    default:
        return {};
    }
}

QVariantMap filteredMenuProperties(int id, const QStringList &propertyNames) {
    const QVariantMap all = rawMenuProperties(id);
    if (propertyNames.isEmpty() || all.isEmpty())
        return all;
    QVariantMap out;
    for (const QString &name : propertyNames) {
        if (all.contains(name))
            out.insert(name, all.value(name));
    }
    return out;
}

bool isValidMenuItemId(int id) {
    return id >= RootItemId && id <= QuitItemId;
}

DBusMenuLayoutItem buildMenuLayout(int id, int depth, const QStringList &propertyNames) {
    DBusMenuLayoutItem item;
    item.id = id;
    item.properties = filteredMenuProperties(id, propertyNames);
    if (id == RootItemId && depth != 0) {
        const int childDepth = (depth < 0) ? -1 : (depth - 1);
        for (const int childId : {OpenItemId, ComposeItemId, SyncItemId, QuitItemId})
            item.children.append(buildMenuLayout(childId, childDepth, propertyNames));
    }
    return item;
}

} // namespace

class StatusNotifierItemAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.StatusNotifierItem")
    Q_CLASSINFO("D-Bus Introspection",
        "  <interface name=\"org.kde.StatusNotifierItem\">\n"
        "    <property access=\"read\" type=\"s\" name=\"Category\"/>\n"
        "    <property access=\"read\" type=\"s\" name=\"Id\"/>\n"
        "    <property access=\"read\" type=\"s\" name=\"Title\"/>\n"
        "    <property access=\"read\" type=\"s\" name=\"Status\"/>\n"
        "    <property access=\"read\" type=\"i\" name=\"WindowId\"/>\n"
        "    <property access=\"read\" type=\"s\" name=\"IconThemePath\"/>\n"
        "    <property access=\"read\" type=\"o\" name=\"Menu\"/>\n"
        "    <property access=\"read\" type=\"b\" name=\"ItemIsMenu\"/>\n"
        "    <property access=\"read\" type=\"s\" name=\"IconName\"/>\n"
        "    <property access=\"read\" type=\"a(iiay)\" name=\"IconPixmap\">\n"
        "      <annotation value=\"TrayIconImageList\" name=\"org.qtproject.QtDBus.QtTypeName\"/>\n"
        "    </property>\n"
        "    <property access=\"read\" type=\"s\" name=\"OverlayIconName\"/>\n"
        "    <property access=\"read\" type=\"a(iiay)\" name=\"OverlayIconPixmap\">\n"
        "      <annotation value=\"TrayIconImageList\" name=\"org.qtproject.QtDBus.QtTypeName\"/>\n"
        "    </property>\n"
        "    <property access=\"read\" type=\"s\" name=\"AttentionIconName\"/>\n"
        "    <property access=\"read\" type=\"a(iiay)\" name=\"AttentionIconPixmap\">\n"
        "      <annotation value=\"TrayIconImageList\" name=\"org.qtproject.QtDBus.QtTypeName\"/>\n"
        "    </property>\n"
        "    <property access=\"read\" type=\"s\" name=\"AttentionMovieName\"/>\n"
        "    <property access=\"read\" type=\"(sa(iiay)ss)\" name=\"ToolTip\">\n"
        "      <annotation value=\"TrayToolTip\" name=\"org.qtproject.QtDBus.QtTypeName\"/>\n"
        "    </property>\n"
        "    <method name=\"ProvideXdgActivationToken\">\n"
        "      <arg name=\"token\" type=\"s\" direction=\"in\"/>\n"
        "    </method>\n"
        "    <method name=\"ContextMenu\">\n"
        "      <arg direction=\"in\" type=\"i\" name=\"x\"/>\n"
        "      <arg direction=\"in\" type=\"i\" name=\"y\"/>\n"
        "    </method>\n"
        "    <method name=\"Activate\">\n"
        "      <arg direction=\"in\" type=\"i\" name=\"x\"/>\n"
        "      <arg direction=\"in\" type=\"i\" name=\"y\"/>\n"
        "    </method>\n"
        "    <method name=\"SecondaryActivate\">\n"
        "      <arg direction=\"in\" type=\"i\" name=\"x\"/>\n"
        "      <arg direction=\"in\" type=\"i\" name=\"y\"/>\n"
        "    </method>\n"
        "    <method name=\"Scroll\">\n"
        "      <arg direction=\"in\" type=\"i\" name=\"delta\"/>\n"
        "      <arg direction=\"in\" type=\"s\" name=\"orientation\"/>\n"
        "    </method>\n"
        "    <signal name=\"NewTitle\"/>\n"
        "    <signal name=\"NewIcon\"/>\n"
        "    <signal name=\"NewAttentionIcon\"/>\n"
        "    <signal name=\"NewOverlayIcon\"/>\n"
        "    <signal name=\"NewMenu\"/>\n"
        "    <signal name=\"NewToolTip\"/>\n"
        "    <signal name=\"NewStatus\">\n"
        "      <arg type=\"s\" name=\"status\"/>\n"
        "    </signal>\n"
        "  </interface>\n")

    Q_PROPERTY(QString Category READ category)
    Q_PROPERTY(QString Id READ id)
    Q_PROPERTY(QString Title READ title)
    Q_PROPERTY(QString Status READ status)
    Q_PROPERTY(int WindowId READ windowId)
    Q_PROPERTY(QString IconThemePath READ iconThemePath)
    Q_PROPERTY(QDBusObjectPath Menu READ menu)
    Q_PROPERTY(bool ItemIsMenu READ itemIsMenu)
    Q_PROPERTY(QString IconName READ iconName)
    Q_PROPERTY(TrayIconImageList IconPixmap READ iconPixmap)
    Q_PROPERTY(QString OverlayIconName READ overlayIconName)
    Q_PROPERTY(TrayIconImageList OverlayIconPixmap READ overlayIconPixmap)
    Q_PROPERTY(QString AttentionIconName READ attentionIconName)
    Q_PROPERTY(TrayIconImageList AttentionIconPixmap READ attentionIconPixmap)
    Q_PROPERTY(QString AttentionMovieName READ attentionMovieName)
    Q_PROPERTY(TrayToolTip ToolTip READ toolTip)

public:
    StatusNotifierItemAdaptor(QObject *parent, TrayService *service)
        : QDBusAbstractAdaptor(parent), m_service(service) {}

    QString category() const { return QStringLiteral("Communications"); }
    QString id() const { return QStringLiteral("mailien"); }
    QString title() const { return m_service->title(); }
    QString status() const { return m_service->status(); }
    int windowId() const { return 0; }
    QString iconThemePath() const { return {}; }
    QDBusObjectPath menu() const { return QDBusObjectPath(QString::fromLatin1(kMenuPath)); }
    bool itemIsMenu() const { return false; }
    QString iconName() const { return QStringLiteral("mailien"); }
    TrayIconImageList iconPixmap() const {
        if (!m_cachedIconLoaded) {
            m_cachedIconPixmaps = renderIconPixmaps();
            m_cachedIconLoaded = true;
        }
        return m_cachedIconPixmaps;
    }
    QString overlayIconName() const { return {}; }
    TrayIconImageList overlayIconPixmap() const { return {}; }
    QString attentionIconName() const { return {}; }
    TrayIconImageList attentionIconPixmap() const { return {}; }
    QString attentionMovieName() const { return {}; }
    TrayToolTip toolTip() const {
        return TrayToolTip{
            QStringLiteral("mailien"),
            TrayIconImageList{},
            m_service->tooltipTitle(),
            m_service->tooltipSubtitle(),
        };
    }

public Q_SLOTS:
    void Activate(int x, int y) {
        Q_UNUSED(x);
        Q_UNUSED(y);
        emit m_service->activateRequested();
    }
    void ContextMenu(int x, int y) {
        Q_UNUSED(x);
        Q_UNUSED(y);
    }
    void ProvideXdgActivationToken(const QString &token) { Q_UNUSED(token); }
    void Scroll(int delta, const QString &orientation) {
        Q_UNUSED(delta);
        Q_UNUSED(orientation);
    }
    void SecondaryActivate(int x, int y) {
        Q_UNUSED(x);
        Q_UNUSED(y);
    }

Q_SIGNALS:
    void NewTitle();
    void NewIcon();
    void NewAttentionIcon();
    void NewOverlayIcon();
    void NewMenu();
    void NewToolTip();
    void NewStatus(const QString &status);

private:
    TrayService *m_service;
    mutable bool m_cachedIconLoaded = false;
    mutable TrayIconImageList m_cachedIconPixmaps;
};

class DBusMenuAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "com.canonical.dbusmenu")
    Q_CLASSINFO("D-Bus Introspection",
        "  <interface name=\"com.canonical.dbusmenu\">\n"
        "    <property access=\"read\" type=\"u\" name=\"Version\"/>\n"
        "    <property access=\"read\" type=\"s\" name=\"TextDirection\"/>\n"
        "    <property access=\"read\" type=\"s\" name=\"Status\"/>\n"
        "    <property access=\"read\" type=\"as\" name=\"IconThemePath\"/>\n"
        "    <method name=\"GetLayout\">\n"
        "      <annotation value=\"DBusMenuLayoutItem\" name=\"org.qtproject.QtDBus.QtTypeName.Out1\"/>\n"
        "      <arg direction=\"in\" type=\"i\" name=\"parentId\"/>\n"
        "      <arg direction=\"in\" type=\"i\" name=\"recursionDepth\"/>\n"
        "      <arg direction=\"in\" type=\"as\" name=\"propertyNames\"/>\n"
        "      <arg direction=\"out\" type=\"u\" name=\"revision\"/>\n"
        "      <arg direction=\"out\" type=\"(ia{sv}av)\" name=\"layout\"/>\n"
        "    </method>\n"
        "    <method name=\"GetGroupProperties\">\n"
        "      <annotation value=\"QList&lt;int&gt;\" name=\"org.qtproject.QtDBus.QtTypeName.In0\"/>\n"
        "      <annotation value=\"DBusMenuItemList\" name=\"org.qtproject.QtDBus.QtTypeName.Out0\"/>\n"
        "      <arg direction=\"in\" type=\"ai\" name=\"ids\"/>\n"
        "      <arg direction=\"in\" type=\"as\" name=\"propertyNames\"/>\n"
        "      <arg direction=\"out\" type=\"a(ia{sv})\" name=\"properties\"/>\n"
        "    </method>\n"
        "    <method name=\"GetProperty\">\n"
        "      <arg direction=\"in\" type=\"i\" name=\"id\"/>\n"
        "      <arg direction=\"in\" type=\"s\" name=\"name\"/>\n"
        "      <arg direction=\"out\" type=\"v\" name=\"value\"/>\n"
        "    </method>\n"
        "    <method name=\"Event\">\n"
        "      <arg direction=\"in\" type=\"i\" name=\"id\"/>\n"
        "      <arg direction=\"in\" type=\"s\" name=\"eventId\"/>\n"
        "      <arg direction=\"in\" type=\"v\" name=\"data\"/>\n"
        "      <arg direction=\"in\" type=\"u\" name=\"timestamp\"/>\n"
        "    </method>\n"
        "    <method name=\"EventGroup\">\n"
        "      <annotation value=\"DBusMenuEventList\" name=\"org.qtproject.QtDBus.QtTypeName.In0\"/>\n"
        "      <annotation value=\"QList&lt;int&gt;\" name=\"org.qtproject.QtDBus.QtTypeName.Out0\"/>\n"
        "      <arg direction=\"in\" type=\"a(isvu)\" name=\"events\"/>\n"
        "      <arg direction=\"out\" type=\"ai\" name=\"idErrors\"/>\n"
        "    </method>\n"
        "    <method name=\"AboutToShow\">\n"
        "      <arg direction=\"in\" type=\"i\" name=\"id\"/>\n"
        "      <arg direction=\"out\" type=\"b\" name=\"needUpdate\"/>\n"
        "    </method>\n"
        "    <method name=\"AboutToShowGroup\">\n"
        "      <annotation value=\"QList&lt;int&gt;\" name=\"org.qtproject.QtDBus.QtTypeName.In0\"/>\n"
        "      <annotation value=\"QList&lt;int&gt;\" name=\"org.qtproject.QtDBus.QtTypeName.Out0\"/>\n"
        "      <annotation value=\"QList&lt;int&gt;\" name=\"org.qtproject.QtDBus.QtTypeName.Out1\"/>\n"
        "      <arg direction=\"in\" type=\"ai\" name=\"ids\"/>\n"
        "      <arg direction=\"out\" type=\"ai\" name=\"updatesNeeded\"/>\n"
        "      <arg direction=\"out\" type=\"ai\" name=\"idErrors\"/>\n"
        "    </method>\n"
        "    <signal name=\"ItemsPropertiesUpdated\">\n"
        "      <annotation value=\"DBusMenuItemList\" name=\"org.qtproject.QtDBus.QtTypeName.In0\"/>\n"
        "      <annotation value=\"DBusMenuItemKeysList\" name=\"org.qtproject.QtDBus.QtTypeName.In1\"/>\n"
        "      <arg direction=\"out\" type=\"a(ia{sv})\" name=\"updatedProps\"/>\n"
        "      <arg direction=\"out\" type=\"a(ias)\" name=\"removedProps\"/>\n"
        "    </signal>\n"
        "    <signal name=\"LayoutUpdated\">\n"
        "      <arg direction=\"out\" type=\"u\" name=\"revision\"/>\n"
        "      <arg direction=\"out\" type=\"i\" name=\"parent\"/>\n"
        "    </signal>\n"
        "    <signal name=\"ItemActivationRequested\">\n"
        "      <arg direction=\"out\" type=\"i\" name=\"id\"/>\n"
        "      <arg direction=\"out\" type=\"u\" name=\"timestamp\"/>\n"
        "    </signal>\n"
        "  </interface>\n")

    Q_PROPERTY(uint Version READ version)
    Q_PROPERTY(QString TextDirection READ textDirection)
    Q_PROPERTY(QString Status READ status)
    Q_PROPERTY(QStringList IconThemePath READ iconThemePath)

public:
    DBusMenuAdaptor(QObject *parent, TrayService *service)
        : QDBusAbstractAdaptor(parent), m_service(service) {}

    uint version() const { return 3; }
    QString textDirection() const { return QStringLiteral("ltr"); }
    QString status() const { return QStringLiteral("normal"); }
    QStringList iconThemePath() const { return {}; }

public Q_SLOTS:
    uint GetLayout(int parentId, int recursionDepth, const QStringList &propertyNames,
                   DBusMenuLayoutItem &layout) {
        layout = buildMenuLayout(parentId, recursionDepth, propertyNames);
        return m_revision;
    }

    DBusMenuItemList GetGroupProperties(const QList<int> &ids, const QStringList &propertyNames) {
        DBusMenuItemList items;
        if (ids.isEmpty()) {
            for (int id = RootItemId; id <= QuitItemId; ++id)
                items.append(DBusMenuItem{id, filteredMenuProperties(id, propertyNames)});
            return items;
        }
        for (const int id : ids) {
            if (isValidMenuItemId(id))
                items.append(DBusMenuItem{id, filteredMenuProperties(id, propertyNames)});
        }
        return items;
    }

    QDBusVariant GetProperty(int id, const QString &name) {
        const QVariant val = rawMenuProperties(id).value(name);
        return QDBusVariant(val.isValid() ? val : QVariant(QString()));
    }

    void Event(int id, const QString &eventId, const QDBusVariant &data, uint timestamp) {
        Q_UNUSED(data);
        Q_UNUSED(timestamp);
        if (eventId != QLatin1String("clicked"))
            return;
        switch (id) {
        case OpenItemId:
            emit m_service->activateRequested();
            break;
        case ComposeItemId:
            emit m_service->composeRequested();
            break;
        case SyncItemId:
            emit m_service->syncRequested();
            break;
        case QuitItemId:
            emit m_service->quitRequested();
            break;
        default:
            break;
        }
    }

    QList<int> EventGroup(const DBusMenuEventList &events) {
        QList<int> errors;
        for (const DBusMenuEvent &ev : events) {
            if (!isValidMenuItemId(ev.id))
                errors.append(ev.id);
            else
                Event(ev.id, ev.eventId, ev.data, ev.timestamp);
        }
        return errors;
    }

    bool AboutToShow(int id) {
        Q_UNUSED(id);
        return false;
    }

    QList<int> AboutToShowGroup(const QList<int> &ids, QList<int> &idErrors) {
        idErrors.clear();
        for (const int id : ids) {
            if (!isValidMenuItemId(id))
                idErrors.append(id);
        }
        return {};
    }

Q_SIGNALS:
    void ItemsPropertiesUpdated(const DBusMenuItemList &updatedProps,
                                const DBusMenuItemKeysList &removedProps);
    void LayoutUpdated(uint revision, int parent);
    void ItemActivationRequested(int id, uint timestamp);

private:
    TrayService *m_service;
    uint m_revision = 1;
};

TrayService::TrayService(QObject *parent) : TrayService(false, parent) {}

TrayService::TrayService(bool demoMode, QObject *parent)
    : QObject(parent), m_demoMode(demoMode) {
    initAdaptors();
}

TrayService::~TrayService() {
    stopInternal(false);
}

void TrayService::initAdaptors() {
    registerTrayDBusTypes();
    m_sniObject = new QObject(this);
    m_sniAdaptor = new StatusNotifierItemAdaptor(m_sniObject, this);
    m_menuObject = new QObject(this);
    m_menuAdaptor = new DBusMenuAdaptor(m_menuObject, this);
}

bool TrayService::isOffscreenPlatform() {
    return qEnvironmentVariable("QT_QPA_PLATFORM") == QLatin1String("offscreen")
           || !qEnvironmentVariableIsEmpty("OMARCHY_LOOK_SCREENSHOT")
           || QGuiApplication::platformName() == QLatin1String("offscreen");
}

void TrayService::setDemoMode(bool demoMode) {
    if (m_demoMode == demoMode)
        return;
    m_demoMode = demoMode;
    if (m_demoMode)
        stop();
}

bool TrayService::start() {
    if (m_demoMode || isOffscreenPlatform())
        return false;
    if (m_registered)
        return m_available;

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return false;

    const QString candidate = QStringLiteral("org.kde.StatusNotifierItem-%1-1")
                                  .arg(QCoreApplication::applicationPid());
    if (!bus.registerService(candidate))
        return false;

    if (!bus.registerObject(QString::fromLatin1(kSniPath), m_sniObject,
                            QDBusConnection::ExportAdaptors)) {
        bus.unregisterService(candidate);
        return false;
    }

    if (!bus.registerObject(QString::fromLatin1(kMenuPath), m_menuObject,
                            QDBusConnection::ExportAdaptors)) {
        bus.unregisterObject(QString::fromLatin1(kSniPath));
        bus.unregisterService(candidate);
        return false;
    }

    m_serviceName = candidate;
    m_registered = true;

    m_watcher = new QDBusServiceWatcher(
        QString::fromLatin1(kWatcherService),
        bus,
        QDBusServiceWatcher::WatchForOwnerChange,
        this);
    connect(m_watcher, &QDBusServiceWatcher::serviceOwnerChanged,
            this, [this](const QString &, const QString &, const QString &newOwner) {
                if (!m_registered)
                    return;
                if (newOwner.isEmpty()) {
                    m_watcherOwner.clear();
                    setAvailable(false);
                } else if (newOwner != m_watcherOwner) {
                    registerWithWatcher();
                }
            });

    registerWithWatcher();
    return m_available;
}

void TrayService::stop() {
    stopInternal(true);
}

void TrayService::stopInternal(bool emitSignals) {
    if (!m_registered)
        return;

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (bus.isConnected()) {
        bus.unregisterObject(QString::fromLatin1(kMenuPath));
        bus.unregisterObject(QString::fromLatin1(kSniPath));
        if (!m_serviceName.isEmpty())
            bus.unregisterService(m_serviceName);
    }

    if (m_watcher) {
        m_watcher->deleteLater();
        m_watcher = nullptr;
    }

    m_registered = false;
    m_serviceName.clear();
    m_watcherOwner.clear();
    setAvailable(false, emitSignals);
}

void TrayService::registerWithWatcher() {
    if (!m_registered)
        return;

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        m_watcherOwner.clear();
        setAvailable(false);
        return;
    }

    QDBusConnectionInterface *iface = bus.interface();
    if (!iface || !iface->isServiceRegistered(QString::fromLatin1(kWatcherService))) {
        m_watcherOwner.clear();
        setAvailable(false);
        return;
    }

    m_watcherOwner = iface->serviceOwner(QString::fromLatin1(kWatcherService)).value();
    if (m_watcherOwner.isEmpty()) {
        setAvailable(false);
        return;
    }

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QString::fromLatin1(kWatcherService),
        QString::fromLatin1(kWatcherPath),
        QString::fromLatin1(kWatcherInterface),
        QStringLiteral("RegisterStatusNotifierItem"));
    msg << m_serviceName;

    auto *callWatcher = new QDBusPendingCallWatcher(bus.asyncCall(msg), this);
    connect(callWatcher, &QDBusPendingCallWatcher::finished,
            this, [this, callWatcher](QDBusPendingCallWatcher *) {
                callWatcher->deleteLater();
                if (!m_registered)
                    return;
                QDBusPendingReply<> reply = *callWatcher;
                setAvailable(!reply.isError());
            });
    setAvailable(true);
}

void TrayService::setAvailable(bool available, bool emitSignal) {
    if (m_available == available)
        return;
    m_available = available;
    if (emitSignal)
        emit availableChanged(m_available);
}

void TrayService::setUnreadCount(int count) {
    const int clamped = qMax(0, count);
    const bool countChanged = (clamped != m_unreadCount);
    m_unreadCount = clamped;

    const QString nextStatus = (clamped > 0)
        ? QStringLiteral("NeedsAttention")
        : QStringLiteral("Active");
    const bool statusChanged = (nextStatus != m_status);
    m_status = nextStatus;

    bool titleChanged = false;
    bool tooltipChanged = false;
    if (!m_hasCustomTooltip) {
        const QString nextTitle = (clamped > 0)
            ? QStringLiteral("Mailien (%1)").arg(clamped)
            : QStringLiteral("Mailien");
        const QString nextSubtitle = (clamped > 0)
            ? (clamped == 1 ? QStringLiteral("1 unread message")
                            : QStringLiteral("%1 unread messages").arg(clamped))
            : QString();
        if (nextTitle != m_title) {
            m_title = nextTitle;
            titleChanged = true;
        }
        if (nextSubtitle != m_tooltipSubtitle || m_tooltipTitle != QStringLiteral("Mailien")) {
            m_tooltipTitle = QStringLiteral("Mailien");
            m_tooltipSubtitle = nextSubtitle;
            tooltipChanged = true;
        }
    }

    if (countChanged)
        emit unreadCountChanged(m_unreadCount);

    if (m_registered && m_sniAdaptor) {
        if (statusChanged)
            emit m_sniAdaptor->NewStatus(m_status);
        if (titleChanged)
            emit m_sniAdaptor->NewTitle();
        if (tooltipChanged)
            emit m_sniAdaptor->NewToolTip();
    }
}

void TrayService::setTooltip(const QString &title, const QString &subtitle) {
    m_hasCustomTooltip = true;
    const QString effectiveTitle = title.isEmpty() ? QStringLiteral("Mailien") : title;
    const bool titleChanged = (effectiveTitle != m_title);
    const bool tooltipChanged = (effectiveTitle != m_tooltipTitle || subtitle != m_tooltipSubtitle);
    m_title = effectiveTitle;
    m_tooltipTitle = effectiveTitle;
    m_tooltipSubtitle = subtitle;

    if (m_registered && m_sniAdaptor) {
        if (titleChanged)
            emit m_sniAdaptor->NewTitle();
        if (tooltipChanged)
            emit m_sniAdaptor->NewToolTip();
    }
}

#include "tray_service.moc"
