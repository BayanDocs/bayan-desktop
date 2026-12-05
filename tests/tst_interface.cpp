// Tests of the interface in QML (src/qml) around the document canvas, against the engine the build links: the "Pages" item before the
// canvas and its scrolling keys, the zoom buttons and their announcements (ADR-0020 §5), plain text for engine strings (threat T18), and
// what the interface shows, announces and does with keyboard focus after engine failures (engine protocol §12.1, §14.2) and when the app
// and its engine do not fit together (§14.1 item 3). They load Main.qml as the application does and run on the offscreen platform, where
// screen readers are played by recording Qt's accessibility events.

#include "canvasaccessible.h"
#include "documentcanvas.h"
#include "documentsession.h"
#include "engine.h"
#include "enginemessages.h"
#include "viewgeometry.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QPointF>
#include <QtCore/QRectF>
#include <QtGui/QAccessible>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtGui/QInputMethodEvent>
#include <QtQml/QQmlApplicationEngine>
#include <QtQml/QQmlContext>
#include <QtQml/QQmlExtensionPlugin>
#include <QtQuick/QQuickItem>
#include <QtQuick/QQuickWindow>
#include <QtQuickControls2/QQuickStyle>
#include <QtTest/QTest>

#include <memory>

// The interface is a static QML module (src/CMakeLists.txt), as in the application.
Q_IMPORT_QML_PLUGIN(Bayan_DesktopPlugin)

using namespace Qt::StringLiterals;

namespace {

using Status = bayan::DocumentSession::Status;

// Whether the linked engine is the stub, which reports a version ending in -stub (also as the stand-in SDK of scripts/test-engine-sdk.sh).
bool isStub() { return bayan::Engine::version().endsWith(u"-stub"_s); }

// The configuration that lets diag.panic make the engine fail (engine protocol §3.3); for the stub, with the restart values that the real
// engine's binding gives four failures within ten minutes (§14.2).
QJsonObject allowPanic() {
  QJsonObject test{{u"allow_panic"_s, true}};
  if (isStub()) {
    const auto restart = [](int number) { return QJsonObject{{u"number"_s, number}, {u"limit"_s, 3}}; };
    test.insert(u"restarts"_s, QJsonArray{restart(1), restart(2), restart(3), QJsonValue::Null});
  }
  return QJsonObject{{u"test"_s, test}};
}

QString restarted(int restart, const QString &document) {
  return u"The engine stopped working and was restarted (%1 of 3). %2"_s.arg(restart).arg(document);
}
const QString closedNow = u"The document was closed and can be reopened."_s;
const QString stillClosed = u"The document is still closed and can be reopened."_s;
const QString stopped = u"The engine stopped. Close BayanDocs and open it again to restart the engine."_s;
const QString updatePrompt =
    u"This installation of BayanDocs is incomplete: the app and its document engine do not fit together. Update BayanDocs, or install it again."_s;

// The announcements screen readers would read (QAccessibleAnnouncementEvent, which QML's Accessible.announce sends), recorded while an
// Announcements object exists.
QStringList &announced() {
  static QStringList messages;
  return messages;
}

void recordAnnouncement(QAccessibleEvent *event) {
  if (event->type() == QAccessible::Announcement) {
    announced().append(
        static_cast<QAccessibleAnnouncementEvent *>(event)->message()); // NOLINT(cppcoreguidelines-pro-type-static-cast-downcast)
  }
}

class Announcements {
public:
  Announcements() : previous_(QAccessible::installUpdateHandler(&recordAnnouncement)) { announced().clear(); }
  ~Announcements() { QAccessible::installUpdateHandler(previous_); }
  Announcements(const Announcements &) = delete;
  Announcements &operator=(const Announcements &) = delete;
  Announcements(Announcements &&) = delete;
  Announcements &operator=(Announcements &&) = delete;

  [[nodiscard]] static const QStringList &messages() { return announced(); }

private:
  QAccessible::UpdateHandler previous_;
};

// The application's window, with its session and engine. The QML engine, and the window with it, goes first.
struct Interface {
  std::unique_ptr<bayan::Engine> engine;
  std::unique_ptr<bayan::DocumentSession> session;
  std::unique_ptr<QQmlApplicationEngine> qml;
  QQuickWindow *window = nullptr;
  QQuickItem *pages = nullptr;
  bayan::DocumentCanvas *canvas = nullptr;
  // The last request posted when the session received the latest unrecoverable engine.error, just before it handled it: requests up to
  // this one were sent while the session still had its document, as it may until it learns of the failure.
  qint64 postedBeforeFailure = -1;
  // The payload of the last view.set the session sent while openInterface() watched.
  QJsonObject lastView;

  Interface() = default;
  Interface(const Interface &) = delete;
  Interface &operator=(const Interface &) = delete;
  Interface(Interface &&) = delete;
  Interface &operator=(Interface &&) = delete;
  ~Interface() {
    qml.reset();
    session.reset();
    engine.reset();
  }

  [[nodiscard]] QQuickItem *item(const QString &name) const { return window->findChild<QQuickItem *>(name); }
};

// Whether the last view.set that the session sent describes what the canvas shows now, worked out as DocumentCanvas::sendView does: the
// viewport of the view geometry of the session's pages and the canvas's size, scroll position and place in the window, its zoom, and the
// window's device pixel ratio.
bool sentTheViewItShows(const Interface &ui) {
  const bayan::DocumentCanvas &canvas = *ui.canvas;
  const double ratio = ui.window->effectiveDevicePixelRatio();
  const QRectF viewport = bayan::ViewGeometry(ui.session->pages(),
                                              bayan::ViewState{
                                                  .zoom = canvas.zoom(),
                                                  .devicePixelRatio = ratio,
                                                  .viewportSize = canvas.size(),
                                                  .contentPosition = QPointF(canvas.contentX(), canvas.contentY()),
                                                  .sceneOffset = canvas.mapToScene(QPointF(0, 0)),
                                              })
                              .viewport();
  const QJsonObject shown{{u"x"_s, viewport.x()}, {u"y"_s, viewport.y()}, {u"width"_s, viewport.width()}, {u"height"_s, viewport.height()}};
  return ui.lastView.value(u"viewport"_s).toObject() == shown && ui.lastView.value(u"zoom"_s) == QJsonValue(canvas.zoom()) &&
         ui.lastView.value(u"device_scale"_s) == QJsonValue(ratio);
}

// Opens the interface on an engine with this configuration and, unless told not to, waits until it shows the document with keyboard focus
// in it and the canvas has sent the view.set for what it shows. The session's first view.set, sent as the document opens, describes the
// canvas as it was before it had its size, and the canvas sends the one for what it shows 100 ms after its view last changed
// (DocumentCanvas::scheduleView: a new size, zoom or device pixel ratio, or new pages), which can come after the document is shown. Without
// this wait it would reach the engine during whichever test came next, and a test that counts or lists the messages sent would find one it
// did not cause.
std::unique_ptr<Interface> openInterface(const QJsonObject &config = {}, bool waitForTheDocument = true) {
  auto ui = std::make_unique<Interface>();
  ui->engine = bayan::Engine::create(config);
  if (!ui->engine) {
    return nullptr;
  }
  ui->engine->setSentObserverForTesting([raw = ui.get()](const QJsonObject &envelope) {
    if (envelope.value(u"type"_s) == u"view.set"_s) {
      raw->lastView = envelope.value(u"payload"_s).toObject();
    }
  });
  // Connected before the session's own connection, so that it runs first.
  QObject::connect(ui->engine.get(), &bayan::Engine::eventReceived, ui->engine.get(),
                   [raw = ui.get()](const QString &type, const QJsonObject &payload) {
                     if (type == u"engine.error"_s && payload.value(u"recoverable"_s) != QJsonValue(true)) {
                       raw->postedBeforeFailure = raw->engine->lastPostedRequest();
                     }
                   });
  ui->session = std::make_unique<bayan::DocumentSession>(*ui->engine);
  ui->qml = std::make_unique<QQmlApplicationEngine>();
  ui->qml->setInitialProperties({{u"session"_s, QVariant::fromValue(ui->session.get())}});
  ui->qml->loadFromModule(u"Bayan.Desktop"_s, u"Main"_s);
  const QList<QObject *> roots = ui->qml->rootObjects();
  ui->window = roots.isEmpty() ? nullptr : qobject_cast<QQuickWindow *>(roots.constFirst());
  if (ui->window == nullptr) {
    return nullptr;
  }
  ui->canvas = ui->window->findChild<bayan::DocumentCanvas *>(u"documentCanvas"_s);
  ui->pages = ui->item(u"pages"_s);
  if (ui->canvas == nullptr || ui->pages == nullptr) {
    return nullptr;
  }
  ui->session->start();
  ui->window->requestActivate();
  if (!waitForTheDocument) {
    ui->engine->setSentObserverForTesting({});
    return ui;
  }
  if (!QTest::qWaitFor([&ui] { return ui->session->status() == Status::Ready && ui->canvas->tilesComplete(); }) ||
      !QTest::qWaitFor([&ui] { return ui->canvas->hasActiveFocus(); }) || !QTest::qWaitFor([&ui] { return sentTheViewItShows(*ui); })) {
    return nullptr;
  }
  ui->engine->setSentObserverForTesting({});
  return ui;
}

QString accessibleName(QObject *object) {
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(object);
  return accessible != nullptr ? accessible->text(QAccessible::Name) : u"<no accessible interface>"_s;
}

QString accessibleDescription(QObject *object) {
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(object);
  return accessible != nullptr ? accessible->text(QAccessible::Description) : u"<no accessible interface>"_s;
}

// The text items of the interface's own QML files (module Bayan.Desktop) under root, not those inside Qt Quick Controls' styles.
QList<QQuickItem *> interfaceTexts(QQuickItem *root) {
  QList<QQuickItem *> texts;
  QList<QQuickItem *> pending{root};
  while (!pending.isEmpty()) {
    QQuickItem *item = pending.takeLast();
    const QQmlContext *context = qmlContext(item);
    if (item->inherits("QQuickText") && context != nullptr && context->baseUrl().path().contains(u"/Bayan/Desktop/"_s)) {
      texts.append(item);
    }
    pending.append(item->childItems());
  }
  return texts;
}

// The item with this name among the items shown under root, also one that a Repeater made, which is no QObject child of the window.
QQuickItem *shownItem(QQuickItem *root, const QString &name) {
  QList<QQuickItem *> pending{root};
  while (!pending.isEmpty()) {
    QQuickItem *item = pending.takeLast();
    if (item->objectName() == name) {
      return item;
    }
    pending.append(item->childItems());
  }
  return nullptr;
}

// Clicks an item in the middle, as the mouse would.
void click(const Interface &ui, const QQuickItem *item) {
  QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint());
}

} // namespace

class TestInterface final : public QObject {
  Q_OBJECT

private slots:
  void initTestCase();
  void thePagesAreATabStopBeforeTheDocument();
  void thePagesScrollWithTheKeysThatTheDocumentSendsToTheEngine();
  void zoomButtonsZoomAndAnnounceTheLevel();
  void everyTextOfTheInterfaceIsPlainText();
  void markupInAnEngineStringIsShownAsPlainText();
  void failuresAreShownAndAnnouncedAndKeepFocusInThePages();
  void aCompositionInProgressNeverReachesAFailedEngine();
  void focusOnTheOfferGoesToThePagesWhenTheOfferGoes();
  void anEngineThatDoesNotFitAsksForAnUpdate();
  void theRibbonCarriesOutTheClipboardCommands();
};

void TestInterface::initTestCase() {
  // As main.cpp does.
  QQuickStyle::setStyle(u"Fusion"_s);
  bayan::installCanvasAccessibleFactory();
}

void TestInterface::thePagesAreATabStopBeforeTheDocument() {
  const auto ui = openInterface();
  QVERIFY(ui);
  // Right before the canvas in the tab order, and a named, focusable pane for screen readers.
  QCOMPARE(ui->canvas->nextItemInFocusChain(false), ui->pages);
  QCOMPARE(ui->pages->nextItemInFocusChain(true), ui->canvas);
  QCOMPARE(accessibleName(ui->pages), u"Pages"_s);
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(ui->pages);
  QVERIFY(accessible != nullptr);
  QCOMPARE(accessible->role(), QAccessible::Pane);
  QVERIFY(accessible->state().focusable);
  QQuickItem *frame = ui->item(u"pagesFocusFrame"_s);
  QVERIFY(frame != nullptr);
  QVERIFY(!frame->isVisible());
  // Shift+Tab from the document reaches the Pages, which show that they have the focus; Tab goes back into the document.
  QTest::keyClick(ui->window, Qt::Key_Backtab, Qt::ShiftModifier);
  QTRY_VERIFY(ui->pages->hasActiveFocus());
  QVERIFY(frame->isVisible());
  QVERIFY(accessible->state().focused);
  QTest::keyClick(ui->window, Qt::Key_Tab);
  QTRY_VERIFY(ui->canvas->hasActiveFocus());
  QVERIFY(!frame->isVisible());
}

void TestInterface::thePagesScrollWithTheKeysThatTheDocumentSendsToTheEngine() {
  const auto ui = openInterface();
  QVERIFY(ui);
  bayan::DocumentCanvas &canvas = *ui->canvas;
  bayan::Engine &engine = *ui->engine;
  const double bottom = canvas.contentHeight() - canvas.height();
  QVERIFY(bottom > bayan::DocumentCanvas::kArrowScrollStep);
  // In the document, the keys go to the engine and the view stays.
  qint64 before = engine.lastPostedRequest();
  QTest::keyClick(ui->window, Qt::Key_PageDown);
  QTest::keyClick(ui->window, Qt::Key_End);
  QTest::keyClick(ui->window, Qt::Key_Down);
  QCOMPARE(engine.lastPostedRequest(), before + 3);
  QTest::qWait(300);
  QCOMPARE(canvas.contentY(), 0.0);
  // On the Pages, they scroll, and nothing goes to the engine.
  ui->pages->forceActiveFocus(Qt::TabFocusReason);
  QVERIFY(ui->pages->hasActiveFocus());
  before = engine.lastPostedRequest();
  QTest::keyClick(ui->window, Qt::Key_PageDown);
  QTRY_COMPARE(canvas.contentY(), std::min(canvas.height() * 0.9, bottom));
  QTest::keyClick(ui->window, Qt::Key_End);
  QTRY_COMPARE(canvas.contentY(), bottom);
  QTest::keyClick(ui->window, Qt::Key_Home);
  QTRY_COMPARE(canvas.contentY(), 0.0);
  QTest::keyClick(ui->window, Qt::Key_Down);
  QTRY_COMPARE(canvas.contentY(), bayan::DocumentCanvas::kArrowScrollStep);
  QTest::keyClick(ui->window, Qt::Key_PageUp);
  QTRY_COMPARE(canvas.contentY(), 0.0);
  QCOMPARE(engine.lastPostedRequest(), before);
  QVERIFY(ui->pages->hasActiveFocus());
}

void TestInterface::zoomButtonsZoomAndAnnounceTheLevel() {
  const auto ui = openInterface();
  QVERIFY(ui);
  QQuickItem *zoomIn = ui->item(u"zoomInButton"_s);
  QQuickItem *zoomOut = ui->item(u"zoomOutButton"_s);
  QQuickItem *level = ui->item(u"zoomLevel"_s);
  QVERIFY(zoomIn != nullptr && zoomOut != nullptr && level != nullptr);
  QCOMPARE(accessibleName(zoomIn), u"Zoom in"_s);
  QCOMPARE(accessibleName(zoomOut), u"Zoom out"_s);
  QCOMPARE(QAccessible::queryAccessibleInterface(zoomIn)->role(), QAccessible::Button);
  QCOMPARE(level->property("text").toString(), u"Zoom 100 %"_s);
  const Announcements announcements;
  click(*ui, zoomIn);
  QCOMPARE(ui->canvas->zoom(), 1.1);
  QCOMPARE(level->property("text").toString(), u"Zoom 110 %"_s);
  QCOMPARE(Announcements::messages(), QStringList{u"Zoom 110 %"_s});
  // From the keyboard: Tab reaches the buttons, which show the focus (visualFocus, ADR-0020 §5), and Space presses them.
  zoomOut->forceActiveFocus(Qt::TabFocusReason);
  QVERIFY(zoomOut->property("visualFocus").toBool());
  QTest::keyClick(ui->window, Qt::Key_Space);
  QCOMPARE(ui->canvas->zoom(), 1.0);
  QCOMPARE(Announcements::messages().last(), u"Zoom 100 %"_s);
  QTest::keyClick(ui->window, Qt::Key_Tab);
  QTRY_VERIFY(zoomIn->hasActiveFocus());
  QVERIFY(zoomIn->property("visualFocus").toBool());
  QVERIFY(!zoomOut->property("visualFocus").toBool());
  // Up to 500 %, where Zoom in is disabled and hands the keyboard focus to Zoom out instead of losing it.
  for (int press = 0; press < 7; ++press) {
    QTest::keyClick(ui->window, Qt::Key_Space);
  }
  QCOMPARE(ui->canvas->zoom(), bayan::DocumentCanvas::kMaximumZoom);
  QCOMPARE(Announcements::messages().last(), u"Zoom 500 %"_s);
  QVERIFY(!zoomIn->isEnabled());
  QTRY_VERIFY(zoomOut->hasActiveFocus());
  QVERIFY(zoomOut->property("visualFocus").toBool());
  QTest::keyClick(ui->window, Qt::Key_Space);
  QCOMPARE(ui->canvas->zoom(), 4.0);
  QVERIFY(zoomIn->isEnabled());
  QCOMPARE(Announcements::messages().size(), 10);
}

void TestInterface::everyTextOfTheInterfaceIsPlainText() {
  // Every text item of the interface's own QML is plain text, so that none can turn engine or document text into markup (threat T18): an
  // <img> in it would load an image, from the network too. Fails if the search no longer finds the texts that show engine data.
  const auto ui = openInterface();
  QVERIFY(ui);
  const QList<QQuickItem *> texts = interfaceTexts(ui->window->contentItem());
  QStringList names;
  for (const QQuickItem *text : std::as_const(texts)) {
    names.append(text->objectName());
    QVERIFY2(text->property("textFormat").toInt() == 0, // Text.PlainText
             qPrintable(u"%1 (%2) is not plain text"_s.arg(text->objectName(), qmlContext(text)->baseUrl().toString())));
  }
  QVERIFY2(texts.size() >= 4, qPrintable(names.join(u", "_s)));
  for (const QString &name : {u"statusText"_s, u"zoomLevel"_s, u"sessionMessage"_s}) {
    QVERIFY2(names.contains(name), qPrintable(name));
  }
}

void TestInterface::markupInAnEngineStringIsShownAsPlainText() {
  if (!isStub()) {
    QSKIP("Needs the stub's engine_version test switch; the other engine's strings hold no markup.");
  }
  // Markup that, shown as rich text, would make the status bar's text nine lines tall; as plain text it is one short line. An engine
  // version is at most 64 printable ASCII characters (engine protocol §14.1 item 6), so the markup is line breaks: a local image's path
  // would not fit on every system, and a longer version breaks the protocol.
  const QString version = u"<b>bold</b><br><br><br><br><br><br><br><br>"_s;
  QVERIFY(version.size() <= 64);
  const auto ui = openInterface(QJsonObject{{u"test"_s, QJsonObject{{u"engine_version"_s, version}}}});
  QVERIFY(ui);
  QQuickItem *status = ui->item(u"statusText"_s);
  QVERIFY(status != nullptr);
  QVERIFY(status->property("text").toString().contains(version));
  QCOMPARE(status->property("lineCount").toInt(), 1);
  QVERIFY2(status->implicitHeight() < 100, qPrintable(QString::number(status->implicitHeight())));
}

void TestInterface::failuresAreShownAndAnnouncedAndKeepFocusInThePages() {
  const auto ui = openInterface(allowPanic());
  QVERIFY(ui);
  bayan::Engine &engine = *ui->engine;
  QQuickItem *message = ui->item(u"sessionMessage"_s);
  QQuickItem *offer = ui->item(u"offerButton"_s);
  QQuickItem *status = ui->item(u"statusText"_s);
  QVERIFY(message != nullptr && offer != nullptr && status != nullptr);
  QVERIFY(!message->isVisible() && !offer->isVisible());
  const Announcements announcements;

  // A failure while the document has the keyboard focus: the message is shown and announced, focus stays in the Pages, and the offer is
  // there, one Tab away, but no key meant for the document takes it.
  QVERIFY(engine.post(u"diag.panic"_s));
  QTRY_COMPARE(message->property("text").toString(), restarted(1, closedNow));
  QVERIFY(message->isVisible());
  QCOMPARE(Announcements::messages(), QStringList{restarted(1, closedNow)});
  QTRY_VERIFY(ui->pages->hasActiveFocus());
  QVERIFY(!ui->canvas->isVisible());
  QVERIFY(offer->isVisible());
  QCOMPARE(offer->property("text").toString(), u"Reopen the document"_s);
  QCOMPARE(accessibleName(offer), u"Reopen the document"_s);
  QCOMPARE(status->property("text").toString(), u"No document open"_s);
  QTest::qWait(200); // The new session's hello has been answered.
  const qint64 hello = engine.lastPostedRequest();
  for (const Qt::Key key : {Qt::Key_Return, Qt::Key_Enter, Qt::Key_Space, Qt::Key_A}) {
    QTest::keyClick(ui->window, key);
  }
  QTest::qWait(200);
  QCOMPARE(engine.lastPostedRequest(), hello);
  QCOMPARE(ui->session->status(), Status::Closed);
  QVERIFY(ui->pages->hasActiveFocus());

  // The user takes the offer from the keyboard: the document is reopened and the keyboard focus goes into it, since the button is gone.
  QTest::keyClick(ui->window, Qt::Key_Tab);
  QTRY_VERIFY(offer->hasActiveFocus());
  QVERIFY(offer->property("visualFocus").toBool());
  QTest::keyClick(ui->window, Qt::Key_Space);
  QTRY_COMPARE(ui->session->status(), Status::Ready);
  QTRY_VERIFY(ui->canvas->hasActiveFocus());
  QVERIFY(!offer->isVisible());
  QVERIFY(!message->isVisible());
  QCOMPARE(Announcements::messages(),
           (QStringList{restarted(1, closedNow), u"Reopening the document…"_s, u"The document was reopened."_s}));

  // Two more failures, the second while the document is closed, and the fourth stops: each is announced, the offer goes at the stop, and
  // focus stays in the Pages throughout.
  QVERIFY(engine.post(u"diag.panic"_s));
  QTRY_COMPARE(message->property("text").toString(), restarted(2, closedNow));
  QTRY_VERIFY(ui->pages->hasActiveFocus());
  QVERIFY(engine.post(u"diag.panic"_s));
  QTRY_COMPARE(message->property("text").toString(), restarted(3, stillClosed));
  QVERIFY(offer->isVisible());
  QVERIFY(engine.post(u"diag.panic"_s));
  QTRY_COMPARE(message->property("text").toString(), stopped);
  QCOMPARE(ui->session->status(), Status::Failed);
  QVERIFY(!offer->isVisible());
  QVERIFY(ui->pages->hasActiveFocus());
  QCOMPARE(status->property("text").toString(), u"Engine stopped"_s);
  QCOMPARE(Announcements::messages().mid(3), (QStringList{restarted(2, closedNow), restarted(3, stillClosed), stopped}));
}

void TestInterface::aCompositionInProgressNeverReachesAFailedEngine() {
  // When a failure closes the document, keyboard focus leaves the canvas, which ends an input-method composition in progress. By then the
  // session has forgotten the document, so the composition goes nowhere: after a restart only the new hello reaches the engine, and after
  // the stop nothing does (engine protocol §12.1, point 1).
  const auto ui = openInterface(allowPanic());
  QVERIFY(ui);
  bayan::Engine &engine = *ui->engine;
  // The input method starts composing "あ" in the document, as a Japanese input method does with the first key.
  const auto compose = [&ui] {
    QInputMethodEvent preedit(u"あ"_s, {QInputMethodEvent::Attribute(QInputMethodEvent::Cursor, 1, 1, QVariant())});
    QCoreApplication::sendEvent(ui->canvas, &preedit);
    return ui->canvas->composing();
  };
  // Requests the session sends before the failure reaches it, such as a view.set, still belong to the live session; the test counts from
  // the moment the session receives the engine.error.
  for (int restart = 1; restart <= 3; ++restart) {
    QVERIFY(compose());
    QVERIFY(engine.post(u"diag.panic"_s));
    QTRY_COMPARE(ui->session->message(), restarted(restart, closedNow));
    QTRY_VERIFY(ui->pages->hasActiveFocus());
    QVERIFY(!ui->canvas->composing());
    QVERIFY(ui->postedBeforeFailure > 0);
    // The new session's hello and, once the restarted engine has welcomed it, its request for the manifest's key data; nothing else.
    QTRY_COMPARE(engine.lastPostedRequest(), ui->postedBeforeFailure + 2);
    QTest::qWait(200);
    QCOMPARE(engine.lastPostedRequest(), ui->postedBeforeFailure + 2);
    ui->session->reopen();
    QTRY_COMPARE(ui->session->status(), Status::Ready);
    ui->canvas->forceActiveFocus(Qt::MouseFocusReason);
    QTRY_VERIFY(ui->canvas->hasActiveFocus());
  }
  QVERIFY(compose());
  const qint64 previous = ui->postedBeforeFailure;
  QVERIFY(engine.post(u"diag.panic"_s));
  QTRY_COMPARE(ui->session->status(), Status::Failed);
  QVERIFY(!ui->canvas->composing());
  QTest::qWait(200);
  QVERIFY(ui->postedBeforeFailure > previous);
  QCOMPARE(engine.lastPostedRequest(), ui->postedBeforeFailure); // Nothing at all.
}

void TestInterface::focusOnTheOfferGoesToThePagesWhenTheOfferGoes() {
  // The offer goes at the stop. Keyboard focus on its button then moves to the Pages: a hidden button would keep it, and the next key would
  // reach an invisible control (ADR-0020 §5, visible focus).
  const auto ui = openInterface(allowPanic());
  QVERIFY(ui);
  bayan::Engine &engine = *ui->engine;
  QQuickItem *offer = ui->item(u"offerButton"_s);
  QVERIFY(offer != nullptr);
  QVERIFY(engine.post(u"diag.panic"_s));
  QTRY_COMPARE(ui->session->message(), restarted(1, closedNow));
  QTRY_VERIFY(ui->pages->hasActiveFocus());
  QTest::keyClick(ui->window, Qt::Key_Tab);
  QTRY_VERIFY(offer->hasActiveFocus());
  QVERIFY(offer->property("visualFocus").toBool());
  // Failures while the offer has the focus: the offer stays, and so does the focus.
  for (int restart = 2; restart <= 3; ++restart) {
    QVERIFY(engine.post(u"diag.panic"_s));
    QTRY_COMPARE(ui->session->message(), restarted(restart, stillClosed));
    QVERIFY(offer->isVisible());
    QVERIFY(offer->hasActiveFocus());
  }
  QVERIFY(engine.post(u"diag.panic"_s));
  QTRY_COMPARE(ui->session->status(), Status::Failed);
  QVERIFY(!offer->isVisible());
  QTRY_COMPARE(ui->window->activeFocusItem(), ui->pages);
  QVERIFY(!offer->hasActiveFocus());
}

void TestInterface::anEngineThatDoesNotFitAsksForAnUpdate() {
  if (!isStub()) {
    QSKIP("Needs the stub's hello test switch, so that the test answers hello itself.");
  }
  // An engine that refuses hello with unsupported_protocol_version cannot work with this app at all (engine protocol §14.1 item 3): the
  // interface shows the update prompt in place of the document and announces it to screen readers. Any other refusal of hello gives the
  // stop message. Either way nothing is offered.
  struct Refusal {
    QString code;
    QJsonObject args;
    QString message;
    QString status;
  };
  for (const Refusal &item : {
           Refusal{
               .code = u"unsupported_protocol_version"_s,
               .args = QJsonObject{{u"supported"_s, QJsonArray{2}}},
               .message = updatePrompt,
               .status = u"Update needed"_s,
           },
           Refusal{
               .code = u"invalid_request"_s,
               .args = QJsonObject{{u"type"_s, u"hello"_s}},
               .message = stopped,
               .status = u"Engine stopped"_s,
           },
       }) {
    const Announcements announcements;
    const auto ui = openInterface(QJsonObject{{u"test"_s, QJsonObject{{u"hello"_s, u"ignore"_s}}}}, false);
    QVERIFY(ui);
    QQuickItem *message = ui->item(u"sessionMessage"_s);
    QQuickItem *offer = ui->item(u"offerButton"_s);
    QQuickItem *status = ui->item(u"statusText"_s);
    QVERIFY(message != nullptr && offer != nullptr && status != nullptr);
    const qint64 hello = ui->engine->lastPostedRequest();
    QVERIFY(hello > 0);
    QString messageId = u"engine-error-"_s + item.code;
    messageId.replace(u'_', u'-');
    const QJsonObject refusal{
        {u"v"_s, 1},
        {u"re"_s, hello},
        {u"ok"_s, false},
        {u"error"_s, QJsonObject{{u"code"_s, item.code}, {u"message_id"_s, messageId}, {u"args"_s, item.args}}},
    };
    QVERIFY(bayan::test::deliver(*ui->engine, refusal, u"hello"_s));
    QTRY_COMPARE(ui->session->status(), Status::Failed);
    QTRY_COMPARE(message->property("text").toString(), item.message);
    QVERIFY(message->isVisible());
    QVERIFY(!offer->isVisible());
    QVERIFY(!ui->canvas->isVisible());
    QCOMPARE(status->property("text").toString(), item.status);
    QTRY_COMPARE(Announcements::messages(), QStringList{item.message});
    QTest::qWait(100);
    QCOMPARE(ui->engine->lastPostedRequest(), hello); // No second hello, and nothing else.
  }
}

void TestInterface::theRibbonCarriesOutTheClipboardCommands() {
  // The ribbon offers the UI manifest's commands with a shell_action that the shell knows, with the engine's labels as plain text, and
  // carries them out through the platform's clipboard (engine protocol §14.3, §14.5): Paste sends the clipboard's text as input.paste,
  // Copy and Cut send clipboard.copy. A click does not take the keyboard focus from the document.
  const auto ui = openInterface();
  QVERIFY(ui);
  QStringList sent;
  ui->engine->setSentObserverForTesting([&sent](const QJsonObject &envelope) { sent.append(envelope.value(u"type"_s).toString()); });
  QQuickItem *cut = shownItem(ui->window->contentItem(), u"command edit.cut"_s);
  QQuickItem *copy = shownItem(ui->window->contentItem(), u"command edit.copy"_s);
  QQuickItem *paste = shownItem(ui->window->contentItem(), u"command edit.paste"_s);
  QVERIFY(cut != nullptr && copy != nullptr && paste != nullptr);
  QCOMPARE(accessibleName(cut), u"Cut"_s);
  QCOMPARE(accessibleName(copy), u"Copy"_s);
  QCOMPARE(accessibleName(paste), u"Paste"_s);
  QGuiApplication::clipboard()->setText(u"from the ribbon"_s);
  click(*ui, paste);
  QTRY_COMPARE(sent, QStringList{u"input.paste"_s});
  click(*ui, copy);
  click(*ui, cut);
  QTRY_COMPARE(sent, (QStringList{u"input.paste"_s, u"clipboard.copy"_s, u"clipboard.copy"_s}));
  QVERIFY(ui->canvas->hasActiveFocus());
  ui->engine->setSentObserverForTesting({});
  // Each button's shortcuts, as the engine writes them for the platform, are its accessible description and its tooltip, which shows them
  // as plain text (threat T18) while the keyboard focus is on the button.
  for (const auto &[button, id] : {std::pair(cut, u"edit.cut"_s), std::pair(copy, u"edit.copy"_s), std::pair(paste, u"edit.paste"_s)}) {
    const QString shortcuts = ui->session->keyBindings().labels(id).join(u", "_s);
    QVERIFY2(!shortcuts.isEmpty(), qPrintable(id));
    QCOMPARE(accessibleDescription(button), shortcuts);
    auto *tip = button->findChild<QObject *>(u"shortcuts"_s);
    QVERIFY2(tip != nullptr, qPrintable(id));
    const auto *label = qvariant_cast<QQuickItem *>(tip->property("contentItem"));
    QVERIFY2(label != nullptr, qPrintable(id));
    QCOMPARE(label->property("text").toString(), shortcuts);
    QCOMPARE(label->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
    QVERIFY(!tip->property("visible").toBool());
    button->forceActiveFocus(Qt::TabFocusReason);
    QTRY_VERIFY2(tip->property("visible").toBool(), qPrintable(id));
    ui->canvas->forceActiveFocus(Qt::OtherFocusReason);
    QTRY_VERIFY2(!tip->property("visible").toBool(), qPrintable(id));
  }
}

QTEST_MAIN(TestInterface)
#include "tst_interface.moc"
