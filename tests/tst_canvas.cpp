// Tests of the document canvas in a window (DESK-002), against the engine the build links. The stub engine (BAYAN_ENGINE=stub) shows one
// test page and has no input or accessibility; the real engine of bayan-core's C SDK (BAYAN_ENGINE=sdk) has CORE-007's mock document with
// an editable line and an accessibility tree. Tests that need the mock document skip with the stub; CI runs them against the real engine.
// They run on the offscreen platform, so input methods and screen readers are played by sending Qt's events and calling Qt's
// accessibility interfaces directly, as the platform bridges would.

#include "accessibletext.h"
#include "canvasnode.h"
#include "documentcanvas.h"
#include "documentsession.h"
#include "engine.h"
#include "enginemessages.h"
#include "pixelprobe.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QList>
#include <QtCore/QMimeData>
#include <QtCore/QSet>
#include <QtGui/QAccessible>
#include <QtGui/QAccessibleEditableTextInterface>
#include <QtGui/QAccessibleTextInterface>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtGui/QInputMethodEvent>
#include <QtGui/QKeySequence>
#include <QtGui/QStyleHints>
#include <QtGui/QTextCharFormat>
#include <QtQuick/QQuickWindow>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

using namespace Qt::StringLiterals;

namespace {

// A window with a canvas showing the engine's document. The canvas is destroyed with the window, before the session and the engine.
struct Fixture {
  std::unique_ptr<bayan::Engine> engine;
  std::unique_ptr<bayan::DocumentSession> session;
  std::unique_ptr<QQuickWindow> window;
  bayan::DocumentCanvas *canvas = nullptr;

  Fixture() = default;
  Fixture(const Fixture &) = delete;
  Fixture &operator=(const Fixture &) = delete;
  Fixture(Fixture &&) = delete;
  Fixture &operator=(Fixture &&) = delete;
  ~Fixture() {
    window.reset();
    session.reset();
    engine.reset();
  }

  [[nodiscard]] bool hasMockDocument() const { return session->features().contains(u"mock_document"_s); }
};

// Opens the engine's document in a new window. The engine is created with the configuration given, and beforeStart, if given, sees it
// before the session sends its first message.
std::unique_ptr<Fixture> openDocument(QSize size = QSize(900, 700), const QJsonObject &config = {},
                                      const std::function<void(bayan::Engine &)> &beforeStart = {}) {
  auto fixture = std::make_unique<Fixture>();
  fixture->engine = bayan::Engine::create(config);
  if (!fixture->engine) {
    return nullptr;
  }
  if (beforeStart) {
    beforeStart(*fixture->engine);
  }
  fixture->session = std::make_unique<bayan::DocumentSession>(*fixture->engine);
  fixture->window = std::make_unique<QQuickWindow>();
  fixture->window->resize(size);
  fixture->canvas = new bayan::DocumentCanvas(fixture->window->contentItem()); // NOLINT(cppcoreguidelines-owning-memory): a child item.
  fixture->canvas->setSize(size);
  fixture->canvas->setSession(fixture->session.get());
  fixture->window->show();
  fixture->session->start();
  if (!QTest::qWaitFor(
          [&fixture] { return fixture->session->status() == bayan::DocumentSession::Status::Ready && fixture->canvas->tilesComplete(); })) {
    return nullptr;
  }
  fixture->window->requestActivate();
  fixture->canvas->forceActiveFocus();
  if (!QTest::qWaitFor([&fixture] { return fixture->canvas->hasActiveFocus(); })) {
    return nullptr;
  }
  return fixture;
}

// The editable node of the accessibility tree (the mock document's editable line), or nullptr.
const bayan::protocol::AccessibleNode *editableNode(const std::optional<bayan::protocol::AccessibleTree> &tree) {
  if (!tree) {
    return nullptr;
  }
  for (const bayan::protocol::AccessibleNode *node : tree->readingOrder()) {
    if (node->editable) {
      return node;
    }
  }
  return nullptr;
}

QString editableText(const bayan::DocumentSession &session) {
  const auto *node = editableNode(session.accessibilityTree());
  return node != nullptr ? node->text : u"<no editable node>"_s;
}

// The accessibility caret's offset in its node, or -1 without a caret.
int caretOffset(const bayan::DocumentSession &session) {
  const auto caret = session.accessibilityCaret();
  return caret ? caret->offset : -1;
}

// A rectangle of a page in the canvas's coordinates, or an empty one.
QRectF itemRect(const bayan::DocumentCanvas &canvas, const std::optional<bayan::protocol::PageRect> &rect) {
  return rect ? canvas.itemRectFor(rect->page, rect->rect).value_or(QRectF()) : QRectF();
}

// Whether the run must have the real engine's mock document: CI sets BAYAN_REQUIRE_MOCK_DOCUMENT when it tests the real SDK, so that the
// tests that need it fail rather than skip if it is missing.
bool mockDocumentRequired() { return qEnvironmentVariableIsSet("BAYAN_REQUIRE_MOCK_DOCUMENT"); }

// Saves what the window shows as <name>@<scale>x.png in the folder that BAYAN_TEST_SCREENSHOTS names, once the canvas shows complete tiles:
// pictures for the DESK-002 report and for looking at a run. Without the variable nothing is saved.
void saveScreenshot(const Fixture &fixture, const QString &name) {
  const QString folder = qEnvironmentVariable("BAYAN_TEST_SCREENSHOTS");
  if (folder.isEmpty() || !QDir().mkpath(folder)) {
    return;
  }
  (void)QTest::qWaitFor([&fixture] { return fixture.canvas->tilesComplete(); });
  const QString file = u"%1@%2x.png"_s.arg(name).arg(fixture.window->effectiveDevicePixelRatio());
  if (!fixture.window->grabWindow().save(QDir(folder).filePath(file))) {
    qWarning("Could not save the screenshot %s", qPrintable(file));
  }
}

std::optional<QString> pixelProblem(const Fixture &fixture) {
  return bayan::compareWithEnginePixels(*fixture.canvas, fixture.window->grabWindow());
}

// Types ASCII text key by key, as a keyboard does (QTest::keyClicks exists only for widgets).
void typeText(QWindow *window, const QString &text) {
  for (const QChar character : text) {
    QTest::keyClick(window, character.toLatin1());
  }
}

void sendIme(QObject *target, const QString &preedit, const QList<QInputMethodEvent::Attribute> &attributes, const QString &commit = {},
             int replaceFrom = 0, int replaceLength = 0) {
  QInputMethodEvent event(preedit, attributes);
  if (!commit.isEmpty() || replaceLength > 0) {
    event.setCommitString(commit, replaceFrom, replaceLength);
  }
  QCoreApplication::sendEvent(target, &event);
}

// What Qt's Windows input context sends while composing: the converted clause highlighted with a background, and the cursor.
QList<QInputMethodEvent::Attribute> clause(int start, int length, int cursor) {
  QTextCharFormat selected;
  selected.setBackground(Qt::black);
  return {
      QInputMethodEvent::Attribute(QInputMethodEvent::TextFormat, start, length, selected),
      QInputMethodEvent::Attribute(QInputMethodEvent::Cursor, cursor, 0, QVariant()),
  };
}

// What a plain composition looks like: an underlined text and a visible cursor.
QList<QInputMethodEvent::Attribute> underlined(int length, int cursor) {
  QTextCharFormat format;
  format.setFontUnderline(true);
  return {
      QInputMethodEvent::Attribute(QInputMethodEvent::TextFormat, 0, length, format),
      QInputMethodEvent::Attribute(QInputMethodEvent::Cursor, cursor, 1, QVariant()),
  };
}

// Plays a platform's input context for the canvas, which the offscreen platform lacks. Like Qt 6.12's Windows input context, it ignores
// commit(); reset() commits the composition it holds with an input-method event and ends it, and Windows does that too when the focus
// object changes while it composes. Like macOS's and IBus's, commit() commits instead (commitsOnCommit).
class PlatformInputMethod {
public:
  PlatformInputMethod(bayan::DocumentCanvas &canvas, bool commitsOnCommit) : canvas_(canvas), commitsOnCommit_(commitsOnCommit) {
    canvas_.setInputMethodControl({.commit = [this] { commit(); }, .reset = [this] { reset(); }});
  }
  ~PlatformInputMethod() { canvas_.setInputMethodControl(bayan::DocumentCanvas::platformInputMethodControl()); }
  PlatformInputMethod(const PlatformInputMethod &) = delete;
  PlatformInputMethod &operator=(const PlatformInputMethod &) = delete;
  PlatformInputMethod(PlatformInputMethod &&) = delete;
  PlatformInputMethod &operator=(PlatformInputMethod &&) = delete;

  // The user types into the composition, which the input method shows as pre-edit text.
  void type(const QString &text) {
    composition_ += text;
    sendIme(&canvas_, composition_, underlined(static_cast<int>(composition_.size()), static_cast<int>(composition_.size())));
  }
  // The user confirms the composition (Enter).
  void confirm() { commitComposition(); }
  // What Windows does when the focus object changes while it composes (QWindowsInputContext::setFocusObject).
  void focusObjectChanged() {
    if (!commitsOnCommit_) {
      reset();
    }
  }
  [[nodiscard]] int resets() const { return resets_; }

private:
  void commit() {
    if (commitsOnCommit_) {
      commitComposition();
    }
  }
  void reset() {
    ++resets_;
    commitComposition();
  }
  void commitComposition() {
    if (composition_.isEmpty()) {
      return;
    }
    QInputMethodEvent event;
    event.setCommitString(composition_);
    composition_.clear();
    QCoreApplication::sendEvent(&canvas_, &event);
  }

  bayan::DocumentCanvas &canvas_;
  bool commitsOnCommit_;
  QString composition_;
  int resets_ = 0;
};

// Clicks on the right half of a character of the editable line, which puts the engine's caret after it.
void clickAfterCharacter(const Fixture &fixture, int index) {
  const auto *node = editableNode(fixture.session->accessibilityTree());
  QVERIFY(node != nullptr && node->bounds && std::cmp_less(index, node->chars.size()));
  const int page = node->bounds.value_or(bayan::protocol::PageRect{}).page;
  const QRectF box =
      itemRect(*fixture.canvas, bayan::protocol::PageRect{.page = page, .rect = node->chars.at(static_cast<std::size_t>(index)).rect});
  QVERIFY(!box.isEmpty());
  const QPoint click(qRound(box.right() - (box.width() / 4)), qRound(box.center().y()));
  QTest::mouseClick(fixture.window.get(), Qt::LeftButton, Qt::NoModifier, fixture.canvas->mapToScene(click).toPoint());
}

// Accessibility events recorded by the update handler (QAccessible::installUpdateHandler).
struct RecordedEvent {
  QAccessible::Event type = QAccessible::InvalidEvent;
  int position = -1;
  QString removed{};
  QString inserted{};
};
std::vector<RecordedEvent> &recordedEvents() {
  static std::vector<RecordedEvent> events;
  return events;
}
void recordEvent(QAccessibleEvent *event) {
  RecordedEvent recorded{.type = event->type()};
  if (event->type() == QAccessible::TextUpdated) {
    const auto *update = static_cast<QAccessibleTextUpdateEvent *>(event); // NOLINT(cppcoreguidelines-pro-type-static-cast-downcast)
    recorded.position = update->changePosition();
    recorded.removed = update->textRemoved();
    recorded.inserted = update->textInserted();
  } else if (event->type() == QAccessible::TextCaretMoved) {
    recorded.position =
        static_cast<QAccessibleTextCursorEvent *>(event)->cursorPosition(); // NOLINT(cppcoreguidelines-pro-type-static-cast-downcast)
  }
  recordedEvents().push_back(recorded);
}

// The messages that the session sends, as the engine accepted them, and the bytes of the blobs of every input.paste as they were when it
// was sent (the session releases them once the engine has answered).
class SentMessages {
public:
  explicit SentMessages(bayan::Engine &engine) : engine_(engine) {
    engine_.setSentObserverForTesting([this](const QJsonObject &envelope) {
      sent_.append(envelope);
      if (envelope.value(u"type"_s) == u"input.paste"_s) {
        for (const auto &item : envelope.value(u"payload"_s).toObject().value(u"items"_s).toArray()) {
          const auto blob = static_cast<bayan::BlobId>(item.toObject().value(u"blob"_s).toInteger(0));
          pasted_.emplace(blob, engine_.blob(blob).value_or(QByteArray()));
        }
      }
    });
  }
  ~SentMessages() { engine_.setSentObserverForTesting({}); }
  SentMessages(const SentMessages &) = delete;
  SentMessages &operator=(const SentMessages &) = delete;
  SentMessages(SentMessages &&) = delete;
  SentMessages &operator=(SentMessages &&) = delete;

  // The type and payload, without doc_id, of every message sent of one of these types, in order.
  [[nodiscard]] QList<QJsonObject> of(const QStringList &types) const {
    QList<QJsonObject> found;
    for (const QJsonObject &envelope : sent_) {
      if (types.contains(envelope.value(u"type"_s).toString())) {
        QJsonObject payload = envelope.value(u"payload"_s).toObject();
        payload.remove(u"doc_id"_s);
        found.append(QJsonObject{{u"type"_s, envelope.value(u"type"_s)}, {u"payload"_s, payload}});
      }
    }
    return found;
  }
  // The input messages sent, which the engine reads as the user's input.
  [[nodiscard]] QList<QJsonObject> inputs() const {
    return of({u"input.key"_s, u"input.text"_s, u"input.select"_s, u"input.composition"_s, u"input.paste"_s, u"input.pointer"_s});
  }
  [[nodiscard]] QByteArray pastedBytes(const QJsonObject &item) const {
    const auto found = pasted_.find(static_cast<bayan::BlobId>(item.value(u"blob"_s).toInteger(0)));
    return found == pasted_.end() ? QByteArray() : found->second;
  }
  void clear() {
    sent_.clear();
    pasted_.clear();
  }

private:
  bayan::Engine &engine_;
  QList<QJsonObject> sent_;
  std::map<bayan::BlobId, QByteArray> pasted_;
};

// The editable line as the engine shows it: its text, and its selection's anchor and focus (both the caret's when nothing is selected).
struct LineState {
  QString text;
  int anchor = -1;
  int focus = -1;
  friend bool operator==(const LineState &, const LineState &) = default;
};

// Lets QTest print a line state when a comparison fails (found by argument-dependent lookup).
char *toString(const LineState &state) {
  return qstrdup(u"\"%1\" from %2 to %3"_s.arg(state.text).arg(state.anchor).arg(state.focus).toUtf8().constData());
}

LineState lineState(const bayan::DocumentSession &session) {
  const auto *node = editableNode(session.accessibilityTree());
  const auto caret = session.accessibilityCaret();
  if (node == nullptr || !caret || caret->node != node->id) {
    return {.text = u"<no caret in the editable line>"_s};
  }
  LineState state{.text = node->text, .anchor = caret->offset, .focus = caret->offset};
  for (const bayan::protocol::TextSelection &selection : session.accessibilitySelection()) {
    if (selection.anchor.node == node->id && selection.focus.node == node->id) {
      state.anchor = selection.anchor.offset;
      state.focus = selection.focus.offset;
    }
  }
  return state;
}

// Gives the editable line a text and a selection with the session's own messages, and waits until the engine shows them.
bool setLine(const Fixture &fixture, const QString &text, int anchor, int focus) {
  const auto *node = editableNode(fixture.session->accessibilityTree());
  if (node == nullptr) {
    return false;
  }
  const quint64 id = node->id;
  fixture.session->sendText(text, bayan::protocol::TextReplace{.node = id, .start = 0, .end = static_cast<int>(node->text.size())});
  fixture.session->sendSelection({.node = id, .offset = anchor}, {.node = id, .offset = focus});
  const LineState wanted{.text = text, .anchor = anchor, .focus = focus};
  return QTest::qWaitFor([&fixture, &wanted] { return lineState(*fixture.session) == wanted; });
}

// Where the editable line's text starts in the canvas's accessible text.
int lineStart(const Fixture &fixture) {
  const auto *node = editableNode(fixture.session->accessibilityTree());
  const auto *segment = node != nullptr ? fixture.canvas->accessibleText().segmentOf(node->id) : nullptr;
  return segment != nullptr ? segment->start : -1;
}

// Clipboard content that records each format the shell asks it for, as a platform's clipboard would answer it.
class RecordingMimeData final : public QMimeData {
public:
  RecordingMimeData(std::map<QString, QByteArray> contents, std::shared_ptr<QStringList> asked)
      : contents_(std::move(contents)), asked_(std::move(asked)) {}
  [[nodiscard]] QStringList formats() const override {
    QStringList formats;
    for (const auto &[format, bytes] : contents_) {
      formats.append(format);
    }
    return formats;
  }
  [[nodiscard]] bool hasFormat(const QString &mimeType) const override { return contents_.contains(mimeType); }

protected:
  [[nodiscard]] QVariant retrieveData(const QString &mimeType, QMetaType /*type*/) const override {
    asked_->append(mimeType);
    const auto found = contents_.find(mimeType);
    return found == contents_.end() ? QVariant() : QVariant(found->second);
  }

private:
  std::map<QString, QByteArray> contents_;
  std::shared_ptr<QStringList> asked_;
};

// Puts clipboard content on the platform's clipboard that offers plain text, HTML and a PNG image, the image as Qt makes it by decoding a
// Windows bitmap, and returns the list of the formats that are asked for.
std::shared_ptr<QStringList> offerOnTheClipboard(const QString &text) {
  auto asked = std::make_shared<QStringList>();
  QGuiApplication::clipboard()->setMimeData(new RecordingMimeData( // NOLINT(cppcoreguidelines-owning-memory): the clipboard owns it.
      {
          {u"text/plain"_s, text.toUtf8()},
          {u"text/html"_s, "<b>bold</b>"_ba},
          {u"image/png"_s, "\x89PNG\r\n\x1a\n"_ba},
      },
      asked));
  return asked;
}

// The conformance vectors of one area, from the repository's copies (engine protocol §15).
QJsonArray conformanceCases(const QString &area) {
  QFile file(u":/bayan/test/conformance/"_s + area + u".json"_s);
  return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object().value(u"cases"_s).toArray() : QJsonArray();
}

} // namespace

class TestCanvas final : public QObject {
  Q_OBJECT

private slots:
  void showsTheEnginesPixels();
  void scrollingShowsTheEnginesPixelsAndStopsAtTheEnds();
  void zoomStretchesTilesUntilTheNewOnesArrive();
  void zoomKeepsThePointUnderThePointer();
  void standInsAreDrawnInTheOrderGiven();
  void aNewDocumentForgetsTheOldDocumentsRevisions();
  void zoomingAsksForTheNewScalesTilesItself();
  void theWheelScrollsAndZooms();
  void onlyTheManifestsKeysGoToTheEngine();
  void scrollWithKeyScrollsLikeAFocusedScroller();
  void zoomInAndOutStepThroughTheZoomSteps();
  void tabLeavesTheCanvas();
  void stubHasNoEditableText();
  void typingReachesTheEditableLine();
  void japaneseCompositionShowsAndCommits();
  void chineseCompositionCommitsTheCandidate();
  void koreanSyllablesCommitOneByOne();
  void cancelledCompositionLeavesTheText();
  void accentMenuReplacesTheCharacterBeforeTheCaret();
  void endingACompositionCommitsItOnceOnWindows();
  void endingACompositionOnMacOSAndLinuxNeedsNoReset();
  void replacementsStayInTheEditableText();
  void clickMovesTheCaret();
  void doubleClickIsTwoPressesAndTwoReleases();
  void inputMethodSeesTheCaretAndTheTextAroundIt();
  void accessibilityExposesTheDocumentText();
  void accessibilityExposesEveryChildOfANodeLoadedInParts();
  void accessibilityReportsTextAndCaretChanges();
  void accessibleEditingGoesThroughTheEngine();
  void aReplacementIsOneMessageAlsoAcrossSurrogatePairs();
  void deletingTheSelectedRangeNamesItsRange();
  void caretAndSelectionGoThroughTheEngine();
  void offsetAtPointAgreesWithTheEnginesHitTest();
  void accessibleTextHasTheEnginesLanguagesDirectionsAndLines();
  void textInputConformanceCasesGoThroughQtsInterfaces();
  void pasteReadsOnlyTheFormatsBothSidesList();
  void pasteReadsNothingWithoutAFormatInCommon();
  void onlyTheReservedClipboardKeysAreTheShells();
  void copyAndCutWriteTheEnginesBytes();
  void copyCutAndPasteReachTheEnginesText();
  void destroyingTheWindowWhileTilesRenderIsSafe();
};

void TestCanvas::showsTheEnginesPixels() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  // Tiles are rendered for the window's device pixels (125 % in app.canvas_scale125), not stretched from 100 %.
  QCOMPARE(fixture->canvas->geometry().scale(), fixture->window->effectiveDevicePixelRatio());
  const auto problem = pixelProblem(*fixture);
  QVERIFY2(!problem, qPrintable(problem.value_or(QString())));
  saveScreenshot(*fixture, u"document"_s);
  // The page area is centred: the margins left and right of the first page are equal.
  const QRectF page = fixture->canvas->geometry().pageItemRect(fixture->session->pages().front());
  QVERIFY(qAbs(page.left() - (fixture->canvas->width() - page.right())) <= 1.0);
}

void TestCanvas::scrollingShowsTheEnginesPixelsAndStopsAtTheEnds() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  QVERIFY(canvas.contentHeight() > canvas.height());
  canvas.scrollBy(0, 300);
  QCOMPARE(canvas.contentY(), 300.0);
  QTRY_VERIFY(canvas.tilesComplete());
  const auto problem = pixelProblem(*fixture);
  QVERIFY2(!problem, qPrintable(problem.value_or(QString())));
  canvas.scrollBy(0, 1e9);
  QCOMPARE(canvas.contentY(), canvas.contentHeight() - canvas.height());
  canvas.scrollBy(0, -1e9);
  QCOMPARE(canvas.contentY(), 0.0);
}

void TestCanvas::zoomStretchesTilesUntilTheNewOnesArrive() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  canvas.resetStatistics();
  canvas.zoomAt(2.0, QPointF(canvas.width() / 2, canvas.height() / 2));
  QCOMPARE(canvas.zoom(), 2.0);
  // Until the zoom settles, the frame shows the old tiles stretched, and is not complete.
  QTRY_VERIFY(canvas.statistics().frames > 0);
  QVERIFY(!canvas.tilesComplete());
  QVERIFY(canvas.statistics().framesWithStandIns > 0 || canvas.statistics().framesWithHoles == 0);
  canvas.commitZoom();
  QTRY_VERIFY(canvas.tilesComplete());
  const auto problem = pixelProblem(*fixture);
  QVERIFY2(!problem, qPrintable(problem.value_or(QString())));
  // The zoom stays within Word's range.
  canvas.setZoom(100);
  QCOMPARE(canvas.zoom(), bayan::DocumentCanvas::kMaximumZoom);
  canvas.setZoom(0);
  QCOMPARE(canvas.zoom(), bayan::DocumentCanvas::kMinimumZoom);
}

void TestCanvas::zoomKeepsThePointUnderThePointer() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  canvas.scrollBy(0, 200);
  const QPointF pointer(300, 250);
  const QPointF before = canvas.geometry().viewSpacePoint(pointer);
  canvas.zoomAt(1.5, pointer);
  const QPointF after = canvas.geometry().viewSpacePoint(pointer);
  // Within a device pixel, which at zoom 1.5 is 12,700 BLU.
  QVERIFY2(qAbs(before.x() - after.x()) < 12'700 && qAbs(before.y() - after.y()) < 12'700,
           qPrintable(u"(%1, %2) became (%3, %4)"_s.arg(before.x()).arg(before.y()).arg(after.x()).arg(after.y())));
}

void TestCanvas::standInsAreDrawnInTheOrderGiven() {
  // The canvas hands the scene graph its stand-ins from the farthest zoom to the closest, so that the sharpest are drawn on top. The node
  // must keep that order, whatever order the tiles first appeared in.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  QQuickWindow &window = *fixture->window;
  QImage image(16, 16, QImage::Format_RGBA8888_Premultiplied);
  image.fill(Qt::white);
  const auto standIn = [&image](double scale) {
    return bayan::CanvasTile{
        .key = {.page = 0, .scale = scale, .column = 0, .row = 0},
        .rect = QRectF(0, 0, 16, 16),
        .image = image,
        .version = 1,
        .current = false,
        .exact = false,
    };
  };
  const bayan::CanvasTile blurry = standIn(1.0);
  const bayan::CanvasTile sharp = standIn(1.25);
  std::vector<std::vector<bayan::TileKey>> orders;
  // Nodes and textures belong to the scene graph: make them while it synchronizes with the GUI thread, as updatePaintNode does.
  const QMetaObject::Connection connection = connect(
      &window, &QQuickWindow::beforeSynchronizing, this,
      [&window, &orders, &blurry, &sharp] {
        if (!orders.empty()) {
          return;
        }
        bayan::CanvasNode node;
        (void)node.setTiles(window, {sharp, blurry}, 8);
        orders.push_back(node.standInOrder());
        (void)node.setTiles(window, {blurry, sharp}, 8);
        orders.push_back(node.standInOrder());
        (void)node.setTiles(window, {blurry, sharp}, 8);
        orders.push_back(node.standInOrder());
      },
      Qt::DirectConnection);
  window.update();
  QTRY_COMPARE(orders.size(), std::size_t{3});
  disconnect(connection);
  QVERIFY(orders.at(0) == (std::vector{sharp.key, blurry.key}));
  QVERIFY(orders.at(1) == (std::vector{blurry.key, sharp.key}));
  QVERIFY(orders.at(2) == orders.at(1));
}

void TestCanvas::aNewDocumentForgetsTheOldDocumentsRevisions() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  // The engine changes the page in a revision far beyond the tiles' (engine protocol §14.6): the canvas keeps showing the tiles it has and
  // asks for them again.
  QSignalSpy invalidated(fixture->session.get(), &bayan::DocumentSession::invalidated);
  const QJsonObject page{
      {u"page"_s, 0},
      {u"rect"_s, QJsonObject{{u"x"_s, 0}, {u"y"_s, 0}, {u"width"_s, 15'544'800}, {u"height"_s, 20'116'800}}},
  };
  QVERIFY(bayan::test::deliver(
      *fixture->engine, bayan::test::engineEvent(u"render.invalidate"_s,
                                                 QJsonObject{{u"doc_id"_s, 1}, {u"revision"_s, 500}, {u"regions"_s, QJsonArray{page}}})));
  QTRY_COMPARE(invalidated.count(), 1);
  QTRY_VERIFY(!canvas.tilesComplete());
  // Another document in the same canvas, from a new engine, whose revisions start again at 1: its tiles are current.
  const auto engine = bayan::Engine::create();
  QVERIFY(engine);
  bayan::DocumentSession session(*engine);
  canvas.setSession(&session);
  session.start();
  QTRY_VERIFY(session.status() == bayan::DocumentSession::Status::Ready);
  QTRY_VERIFY(canvas.tilesComplete());
  canvas.setSession(nullptr);
}

void TestCanvas::zoomingAsksForTheNewScalesTilesItself() {
  // A new zoom invalidates nothing in print mode (engine protocol §14.6 item 2): the canvas asks for the tiles of the new scale by itself,
  // and shows them complete without any render.invalidate.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  QSignalSpy invalidated(fixture->session.get(), &bayan::DocumentSession::invalidated);
  const qint64 rendered = canvas.statistics().tilesRendered;
  canvas.setZoom(1.5);
  canvas.commitZoom();
  QTRY_VERIFY(canvas.tilesComplete());
  QVERIFY(canvas.statistics().tilesRendered > rendered);
  QCOMPARE(invalidated.count(), 0);
  const auto problem = pixelProblem(*fixture);
  QVERIFY2(!problem, qPrintable(problem.value_or(QString())));
}

void TestCanvas::theWheelScrollsAndZooms() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  // A mouse wheel notch scrolls down by the platform's lines per notch.
  QWheelEvent wheel(QPointF(100, 100), fixture->window->mapToGlobal(QPointF(100, 100)), QPoint(), QPoint(0, -120), Qt::NoButton,
                    Qt::NoModifier, Qt::NoScrollPhase, false);
  QCoreApplication::sendEvent(&canvas, &wheel);
  QTRY_VERIFY(canvas.contentY() > 0.0);
  // With Control, it zooms.
  QWheelEvent zoomWheel(QPointF(100, 100), fixture->window->mapToGlobal(QPointF(100, 100)), QPoint(), QPoint(0, 120), Qt::NoButton,
                        Qt::ControlModifier, Qt::NoScrollPhase, false);
  QCoreApplication::sendEvent(&canvas, &zoomWheel);
  QCOMPARE(canvas.zoom(), 1.1);
}

void TestCanvas::onlyTheManifestsKeysGoToTheEngine() {
  // Engine protocol §14.3: a press goes to the engine as input.key exactly when the manifest's key data say so, which both engines resolve
  // for this platform: the document keys (Page Up, Page Down, Home, End and the arrows, with any modifiers, Escape) and the bindings
  // (Control +B, or Command+B on macOS, which Qt reports as Control there). Typed text goes as input.text only. The clipboard keys that the
  // manifest reserves are the shell's, which carries them out through the platform's clipboard (§14.5): clipboard.copy and input.paste,
  // never input.key (onlyTheReservedClipboardKeysAreTheShells checks the platform's other clipboard sequences). Control with
  // =, +, - or 0, which no manifest binds yet, Tab and the modifier keys themselves stay with Qt. The view neither scrolls nor zooms.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  bayan::Engine &engine = *fixture->engine;
  QTRY_VERIFY(!fixture->session->keyBindings().manifest().commands.empty());
  QTest::qWait(300); // Lets a view.set scheduled while the document opened go out first.
  QStringList sent;
  engine.setSentObserverForTesting([&sent](const QJsonObject &envelope) { sent.append(envelope.value(u"type"_s).toString()); });
  // Text to paste, in the one format that both sides list.
  QGuiApplication::clipboard()->setText(u"x"_s);
  struct Press {
    Qt::Key key;
    Qt::KeyboardModifiers modifiers;
    QString text;
    QStringList messages;
  };
  const QStringList key{u"input.key"_s};
  const std::vector<Press> presses{
      {.key = Qt::Key_PageDown, .modifiers = Qt::NoModifier, .text = {}, .messages = key},
      {.key = Qt::Key_PageUp, .modifiers = Qt::NoModifier, .text = {}, .messages = key},
      {.key = Qt::Key_End, .modifiers = Qt::NoModifier, .text = {}, .messages = key},
      {.key = Qt::Key_Home, .modifiers = Qt::NoModifier, .text = {}, .messages = key},
      {.key = Qt::Key_End, .modifiers = Qt::ControlModifier, .text = {}, .messages = key},
      {.key = Qt::Key_Home, .modifiers = Qt::ControlModifier, .text = {}, .messages = key},
      {.key = Qt::Key_PageDown, .modifiers = Qt::ShiftModifier, .text = {}, .messages = key},
      {.key = Qt::Key_Down, .modifiers = Qt::NoModifier, .text = {}, .messages = key},
      {.key = Qt::Key_Up, .modifiers = Qt::NoModifier, .text = {}, .messages = key},
      {.key = Qt::Key_Escape, .modifiers = Qt::NoModifier, .text = {}, .messages = key},
      {.key = Qt::Key_B, .modifiers = Qt::ControlModifier, .text = {}, .messages = key},
      {.key = Qt::Key_A, .modifiers = Qt::NoModifier, .text = u"a"_s, .messages = {u"input.text"_s}},
      {.key = Qt::Key_Equal, .modifiers = Qt::ControlModifier, .text = {}, .messages = {}},
      {.key = Qt::Key_Plus, .modifiers = Qt::ControlModifier, .text = {}, .messages = {}},
      {.key = Qt::Key_Minus, .modifiers = Qt::ControlModifier, .text = {}, .messages = {}},
      {.key = Qt::Key_0, .modifiers = Qt::ControlModifier, .text = {}, .messages = {}},
      {.key = Qt::Key_C, .modifiers = Qt::ControlModifier, .text = {}, .messages = {u"clipboard.copy"_s}},
      {.key = Qt::Key_V, .modifiers = Qt::ControlModifier, .text = {}, .messages = {u"input.paste"_s}},
      {.key = Qt::Key_F6, .modifiers = Qt::NoModifier, .text = {}, .messages = {}},
  };
  for (const Press &press : presses) {
    sent.clear();
    if (press.text.isEmpty()) {
      QTest::keyClick(fixture->window.get(), press.key, press.modifiers);
    } else {
      QTest::keyClick(fixture->window.get(), press.text.at(0).toLatin1(), press.modifiers);
    }
    QVERIFY2(sent == press.messages, qPrintable(QKeySequence(press.key | press.modifiers).toString() + u": "_s + sent.join(u", "_s)));
  }
  QTest::qWait(300); // Longer than a smooth scroll and than the zoom settling.
  QCOMPARE(canvas.zoom(), 1.0);
  QCOMPARE(canvas.contentY(), 0.0);
  QCOMPARE(canvas.contentX(), 0.0);
  // Tab moves the keyboard focus on (tabLeavesTheCanvas) and sends nothing.
  sent.clear();
  QTest::keyClick(fixture->window.get(), Qt::Key_Tab);
  QVERIFY(sent.isEmpty());
  engine.setSentObserverForTesting({});
}

void TestCanvas::scrollWithKeyScrollsLikeAFocusedScroller() {
  // The keys of the document area, the "Pages" item before the canvas (DocumentArea.qml).
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  const double bottom = canvas.contentHeight() - canvas.height();
  QVERIFY(bottom > bayan::DocumentCanvas::kArrowScrollStep);
  // QML hands the key event's modifiers over as a number.
  const auto flags = [](Qt::KeyboardModifiers modifiers) { return static_cast<int>(modifiers.toInt()); };
  const int none = flags(Qt::NoModifier);
  // Page Down scrolls by most of the view (or to the end, if the pages are shorter than that).
  QVERIFY(canvas.scrollWithKey(Qt::Key_PageDown, none));
  QTRY_COMPARE(canvas.contentY(), std::min(canvas.height() * 0.9, bottom));
  QVERIFY(canvas.scrollWithKey(Qt::Key_PageUp, none));
  QTRY_COMPARE(canvas.contentY(), 0.0);
  QVERIFY(canvas.scrollWithKey(Qt::Key_End, none));
  QTRY_COMPARE(canvas.contentY(), bottom);
  QVERIFY(canvas.scrollWithKey(Qt::Key_Home, flags(Qt::ControlModifier)));
  QTRY_COMPARE(canvas.contentY(), 0.0);
  QVERIFY(canvas.scrollWithKey(Qt::Key_End, flags(Qt::ControlModifier | Qt::KeypadModifier)));
  QTRY_COMPARE(canvas.contentY(), bottom);
  QVERIFY(canvas.scrollWithKey(Qt::Key_Home, none));
  QTRY_COMPARE(canvas.contentY(), 0.0);
  QVERIFY(canvas.scrollWithKey(Qt::Key_Down, none));
  QTRY_COMPARE(canvas.contentY(), bayan::DocumentCanvas::kArrowScrollStep);
  QVERIFY(canvas.scrollWithKey(Qt::Key_Up, none));
  QTRY_COMPARE(canvas.contentY(), 0.0);
  // Sideways once the pages are wider than the view.
  canvas.setZoom(2.0);
  QVERIFY(canvas.contentWidth() - canvas.width() > bayan::DocumentCanvas::kArrowScrollStep);
  const double left = canvas.contentX();
  QVERIFY(canvas.scrollWithKey(Qt::Key_Right, none));
  QTRY_COMPARE(canvas.contentX(), left + bayan::DocumentCanvas::kArrowScrollStep);
  QVERIFY(canvas.scrollWithKey(Qt::Key_Left, none));
  QTRY_COMPARE(canvas.contentX(), left);
  // Other keys and modifiers are not the area's.
  for (const auto &[key, modifiers] : std::vector<std::pair<int, int>>{
           {Qt::Key_PageDown, flags(Qt::ShiftModifier)},
           {Qt::Key_Home, flags(Qt::AltModifier)},
           {Qt::Key_Down, flags(Qt::ControlModifier)},
           {Qt::Key_A, none},
           {Qt::Key_Tab, none},
           {Qt::Key_Space, none},
           {Qt::Key_Return, none},
       }) {
    QVERIFY2(!canvas.scrollWithKey(key, modifiers), qPrintable(u"key %1, modifiers %2"_s.arg(key).arg(modifiers)));
  }
}

void TestCanvas::zoomInAndOutStepThroughTheZoomSteps() {
  // The Zoom in and Zoom out buttons' steps: the web shell's, and 10 %, the canvas's smallest zoom.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  canvas.zoomIn();
  QCOMPARE(canvas.zoom(), 1.1);
  canvas.zoomIn();
  QCOMPARE(canvas.zoom(), 1.25);
  canvas.zoomOut();
  canvas.zoomOut();
  canvas.zoomOut();
  QCOMPARE(canvas.zoom(), 0.9);
  // From between two steps (the wheel and pinching zoom freely), to the next step either way.
  canvas.setZoom(1.3);
  canvas.zoomOut();
  QCOMPARE(canvas.zoom(), 1.25);
  canvas.setZoom(1.3);
  canvas.zoomIn();
  QCOMPARE(canvas.zoom(), 1.5);
  canvas.setZoom(0.15);
  QVERIFY(canvas.canZoomOut());
  canvas.zoomOut();
  QCOMPARE(canvas.zoom(), bayan::DocumentCanvas::kMinimumZoom);
  QVERIFY(!canvas.canZoomOut());
  canvas.zoomOut();
  QCOMPARE(canvas.zoom(), bayan::DocumentCanvas::kMinimumZoom);
  canvas.zoomIn();
  QCOMPARE(canvas.zoom(), 0.25);
  canvas.setZoom(4.5);
  QVERIFY(canvas.canZoomIn());
  canvas.zoomIn();
  QCOMPARE(canvas.zoom(), bayan::DocumentCanvas::kMaximumZoom);
  QVERIFY(!canvas.canZoomIn());
  canvas.zoomIn();
  QCOMPARE(canvas.zoom(), bayan::DocumentCanvas::kMaximumZoom);
  QCOMPARE(bayan::DocumentCanvas::kZoomSteps.front(), bayan::DocumentCanvas::kMinimumZoom);
  QCOMPARE(bayan::DocumentCanvas::kZoomSteps.back(), bayan::DocumentCanvas::kMaximumZoom);
  QVERIFY(std::ranges::is_sorted(bayan::DocumentCanvas::kZoomSteps));
}

void TestCanvas::tabLeavesTheCanvas() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  // A second focusable item after the canvas: Tab must move the focus there, so keyboard users are never trapped in the document.
  QQuickItem next(fixture->window->contentItem());
  next.setActiveFocusOnTab(true);
  QTest::keyClick(fixture->window.get(), Qt::Key_Tab);
  QTRY_VERIFY(next.hasActiveFocus());
}

void TestCanvas::stubHasNoEditableText() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (fixture->hasMockDocument()) {
    QSKIP("The real engine has an editable line; this checks the stub.");
  }
  QVERIFY(!fixture->canvas->inputMethodQuery(Qt::ImEnabled).toBool());
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(fixture->canvas);
  QVERIFY(accessible != nullptr && accessible->textInterface() != nullptr);
  QCOMPARE(accessible->textInterface()->characterCount(), 0);
  QCOMPARE(accessible->text(QAccessible::Name), u"Document"_s);
}

void TestCanvas::typingReachesTheEditableLine() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  typeText(fixture->window.get(), u"Hi there"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"Hi there"_s);
  // Backspace removes the "e" before the caret; two steps left and Delete remove the "e" after it: "Hi th|er" becomes "Hi th|r".
  QTest::keyClick(fixture->window.get(), Qt::Key_Backspace);
  QTest::keyClick(fixture->window.get(), Qt::Key_Left);
  QTest::keyClick(fixture->window.get(), Qt::Key_Left);
  QTest::keyClick(fixture->window.get(), Qt::Key_Delete);
  QTRY_COMPARE(editableText(*fixture->session), u"Hi thr"_s);
  QCOMPARE(caretOffset(*fixture->session), 5);
  // A shortcut types nothing.
  QTest::keyClick(fixture->window.get(), Qt::Key_A, Qt::ControlModifier);
  typeText(fixture->window.get(), u"!"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"Hi th!r"_s);
  // The canvas shows the engine's new pixels.
  QTRY_VERIFY(fixture->canvas->tilesComplete());
  saveScreenshot(*fixture, u"typing"_s);
  const auto problem = pixelProblem(*fixture);
  QVERIFY2(!problem, qPrintable(problem.value_or(QString())));
}

void TestCanvas::japaneseCompositionShowsAndCommits() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  typeText(fixture->window.get(), u"a"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"a"_s);
  // Romaji input: n, ni, nih, niho, nihon... the input method shows kana as pre-edit text.
  sendIme(&canvas, u"ｎ"_s, underlined(1, 1));
  sendIme(&canvas, u"に"_s, underlined(1, 1));
  sendIme(&canvas, u"にほ"_s, underlined(2, 2));
  sendIme(&canvas, u"にほん"_s, underlined(3, 3));
  QVERIFY(canvas.composing());
  // The engine shows the composition at the caret, inside the editable line.
  QTRY_COMPARE(editableText(*fixture->session), u"aにほん"_s);
  saveScreenshot(*fixture, u"ime-japanese-kana"_s);
  // Space converts: the whole clause is selected.
  sendIme(&canvas, u"日本"_s, clause(0, 2, 0));
  QTRY_COMPARE(editableText(*fixture->session), u"a日本"_s);
  QTRY_VERIFY(canvas.tilesComplete());
  const auto composing = pixelProblem(*fixture);
  QVERIFY2(!composing, qPrintable(composing.value_or(QString())));
  saveScreenshot(*fixture, u"ime-japanese-converted"_s);
  // Enter commits.
  sendIme(&canvas, QString(), {}, u"日本"_s);
  QVERIFY(!canvas.composing());
  typeText(fixture->window.get(), u"b"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"a日本b"_s);
  saveScreenshot(*fixture, u"ime-japanese-committed"_s);
  QCOMPARE(caretOffset(*fixture->session), 4);
}

void TestCanvas::chineseCompositionCommitsTheCandidate() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  // Pinyin: the letters are the pre-edit text; choosing a candidate commits the characters.
  sendIme(&canvas, u"zhong"_s, underlined(5, 5));
  sendIme(&canvas, u"zhong'wen"_s, underlined(9, 9));
  QTRY_COMPARE(editableText(*fixture->session), u"zhong'wen"_s);
  saveScreenshot(*fixture, u"ime-chinese-pinyin"_s);
  sendIme(&canvas, QString(), {}, u"中文"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"中文"_s);
  saveScreenshot(*fixture, u"ime-chinese-committed"_s);
  QVERIFY(!canvas.composing());
}

void TestCanvas::koreanSyllablesCommitOneByOne() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  // 2-Set Korean: g k s → 한 is composed letter by letter; the next consonant commits it and starts the next syllable.
  sendIme(&canvas, u"ㅎ"_s, clause(0, 1, 0));
  sendIme(&canvas, u"하"_s, clause(0, 1, 0));
  sendIme(&canvas, u"한"_s, clause(0, 1, 0));
  QTRY_COMPARE(editableText(*fixture->session), u"한"_s);
  sendIme(&canvas, u"ㄱ"_s, clause(0, 1, 0), u"한"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"한ㄱ"_s);
  saveScreenshot(*fixture, u"ime-korean-composing"_s);
  sendIme(&canvas, u"그"_s, clause(0, 1, 0));
  sendIme(&canvas, u"글"_s, clause(0, 1, 0));
  sendIme(&canvas, QString(), {}, u"글"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"한글"_s);
  saveScreenshot(*fixture, u"ime-korean-committed"_s);
  QVERIFY(!canvas.composing());
}

void TestCanvas::cancelledCompositionLeavesTheText() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  typeText(fixture->window.get(), u"xy"_s);
  sendIme(&canvas, u"か"_s, underlined(1, 1));
  QTRY_COMPARE(editableText(*fixture->session), u"xyか"_s);
  // Escape in the input method: an empty pre-edit without a commit.
  sendIme(&canvas, QString(), {});
  QTRY_COMPARE(editableText(*fixture->session), u"xy"_s);
  QVERIFY(!canvas.composing());
}

void TestCanvas::accentMenuReplacesTheCharacterBeforeTheCaret() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  // macOS: hold "e", choose "é": the input method replaces the "e" before the caret.
  typeText(fixture->window.get(), u"caf"_s);
  typeText(fixture->window.get(), u"e"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"cafe"_s);
  sendIme(fixture->canvas, QString(), {}, u"é"_s, -1, 1);
  QTRY_COMPARE(editableText(*fixture->session), u"café"_s);
}

void TestCanvas::endingACompositionCommitsItOnceOnWindows() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  PlatformInputMethod ime(*fixture->canvas, false);
  typeText(fixture->window.get(), u"ab"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"ab"_s);
  // A click in the line while composing commits the composition once, and the input method starts afresh with the next key.
  ime.type(u"ねこ"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"abねこ"_s);
  clickAfterCharacter(*fixture, 3);
  QTRY_VERIFY(!fixture->canvas->composing());
  ime.type(u"か"_s);
  ime.confirm();
  QTRY_COMPARE(editableText(*fixture->session), u"abねこか"_s);
  // Moving the focus away while composing commits it once, also when the input method resets for the new focus object.
  ime.type(u"い"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"abねこかい"_s);
  QQuickItem next(fixture->window->contentItem());
  next.forceActiveFocus(Qt::TabFocusReason);
  QTRY_VERIFY(next.hasActiveFocus());
  ime.focusObjectChanged();
  QTRY_VERIFY(!fixture->canvas->composing());
  QTest::qWait(100); // Nothing else arrives.
  QCOMPARE(editableText(*fixture->session), u"abねこかい"_s);
  QCOMPARE(ime.resets(), 3);
}

void TestCanvas::endingACompositionOnMacOSAndLinuxNeedsNoReset() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  // macOS's and IBus's input contexts commit on commit(); the canvas then has nothing left to reset or to commit itself.
  PlatformInputMethod ime(*fixture->canvas, true);
  ime.type(u"ねこ"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"ねこ"_s);
  clickAfterCharacter(*fixture, 1);
  QTRY_VERIFY(!fixture->canvas->composing());
  QTest::qWait(100);
  QCOMPARE(editableText(*fixture->session), u"ねこ"_s);
  QCOMPARE(ime.resets(), 0);
}

void TestCanvas::replacementsStayInTheEditableText() {
  // The range comes from the input method, relative to the caret. Without editable text at the caret (the stub), there is nothing it could
  // replace, and the engine is not asked to.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  QTest::qWait(250); // Let a delayed view.set go first.
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    const qint64 before = fixture->engine->lastPostedRequest();
    sendIme(&canvas, QString(), {}, u"X"_s, -1'000'000, 2'000'000);
    QCOMPARE(fixture->engine->lastPostedRequest(), before);
    return;
  }
  // A range that reaches beyond both ends of the text replaces all of it.
  typeText(fixture->window.get(), u"abcd"_s);
  QTest::keyClick(fixture->window.get(), Qt::Key_Left);
  // The whole line, not only the caret, which is at 3 after "abc" too, before "d" and the arrow have reached the engine.
  QTRY_COMPARE(lineState(*fixture->session), (LineState{.text = u"abcd"_s, .anchor = 3, .focus = 3}));
  sendIme(&canvas, QString(), {}, u"X"_s, -1'000'000, 2'000'000);
  QTRY_COMPARE(editableText(*fixture->session), u"X"_s);
  QTRY_COMPARE(caretOffset(*fixture->session), 1);
  // The extremes of int count exactly: from the smallest, the largest ends one code unit before the caret, so "abc" goes, "d" stays.
  QVERIFY(setLine(*fixture, u"abcd"_s, 4, 4));
  sendIme(&canvas, QString(), {}, u"Y"_s, std::numeric_limits<int>::min(), std::numeric_limits<int>::max());
  QTRY_COMPARE(editableText(*fixture->session), u"Yd"_s);
  // From the caret to beyond the end.
  QVERIFY(setLine(*fixture, u"abcd"_s, 1, 1));
  sendIme(&canvas, QString(), {}, u"Z"_s, 0, std::numeric_limits<int>::max());
  QTRY_COMPARE(editableText(*fixture->session), u"aZ"_s);
  // A range entirely outside the text, after it or before it, and an insertion beyond it, hold nothing to replace: nothing is sent.
  QVERIFY(setLine(*fixture, u"abcd"_s, 2, 2));
  SentMessages sent(*fixture->engine);
  sendIme(&canvas, QString(), {}, QString(), 3, 4);
  sendIme(&canvas, QString(), {}, u"W"_s, -5, 3);
  sendIme(&canvas, QString(), {}, u"W"_s, 9, 0);
  QTest::qWait(100);
  QCOMPARE(sent.inputs(), QList<QJsonObject>());
  QCOMPARE(lineState(*fixture->session), (LineState{.text = u"abcd"_s, .anchor = 2, .focus = 2}));
}

void TestCanvas::clickMovesTheCaret() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  typeText(fixture->window.get(), u"abcdef"_s);
  QTRY_COMPARE(caretOffset(*fixture->session), 6);
  // Click on the left part of the third character's box: the engine puts the caret before it.
  const auto *node = editableNode(fixture->session->accessibilityTree());
  QVERIFY(node != nullptr && node->chars.size() == 6 && node->bounds);
  const int page = node->bounds.value_or(bayan::protocol::PageRect{}).page;
  const QRectF box = itemRect(*fixture->canvas, bayan::protocol::PageRect{.page = page, .rect = node->chars.at(2).rect});
  QVERIFY(!box.isEmpty());
  const QPoint click(qRound(box.left() + (box.width() / 4)), qRound(box.center().y()));
  QTest::mouseClick(fixture->window.get(), Qt::LeftButton, Qt::NoModifier, fixture->canvas->mapToScene(click).toPoint());
  QTRY_COMPARE(caretOffset(*fixture->session), 2);
  typeText(fixture->window.get(), u"X"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"abXcdef"_s);
}

void TestCanvas::doubleClickIsTwoPressesAndTwoReleases() {
  // Works with either engine: every pointer message is a request, so the engine's request count tells how many the canvas sent.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  QWindow *window = fixture->window.get();
  const QPoint point = fixture->canvas->mapToScene(QPointF(200, 200)).toPoint();
  // Let a delayed view.set go first; then nothing but the clicks sends messages.
  QTest::qWait(250);
  const qint64 before = fixture->engine->lastPostedRequest();
  QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, point);
  QCOMPARE(fixture->engine->lastPostedRequest() - before, 2);
  // Qt Quick delivers a double click as press, release, press, double click, release: the engine gets two presses (the second with two
  // clicks) and two releases, not a third press without a release.
  QTest::qWait(QGuiApplication::styleHints()->mouseDoubleClickInterval() + 50);
  QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier, point);
  QCOMPARE(fixture->engine->lastPostedRequest() - before, 6);
}

void TestCanvas::inputMethodSeesTheCaretAndTheTextAroundIt() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  typeText(fixture->window.get(), u"hello"_s);
  QTRY_COMPARE(canvas.inputMethodQuery(Qt::ImSurroundingText).toString(), u"hello"_s);
  QVERIFY(canvas.inputMethodQuery(Qt::ImEnabled).toBool());
  QCOMPARE(canvas.inputMethodQuery(Qt::ImCursorPosition).toInt(), 5);
  QCOMPARE(canvas.inputMethodQuery(Qt::ImTextBeforeCursor).toString(), u"hello"_s);
  QCOMPARE(canvas.inputMethodQuery(Qt::ImTextAfterCursor).toString(), QString());
  // The cursor rectangle is the engine's caret, inside the editable line's box.
  const QRectF cursor = canvas.inputMethodQuery(Qt::ImCursorRectangle).toRectF();
  const auto *node = editableNode(fixture->session->accessibilityTree());
  QVERIFY(node != nullptr);
  const QRectF frame = itemRect(canvas, node->bounds);
  QVERIFY(!frame.isEmpty() && !cursor.isEmpty());
  QVERIFY2(frame.contains(cursor.center()), "the input method's cursor rectangle is not in the editable line");
  // While composing, the input method sees the text from before the composition, and the cursor rectangle follows the composition.
  sendIme(&canvas, u"ねこ"_s, underlined(2, 2));
  QTRY_COMPARE(editableText(*fixture->session), u"helloねこ"_s);
  QCOMPARE(canvas.inputMethodQuery(Qt::ImSurroundingText).toString(), u"hello"_s);
  QCOMPARE(canvas.inputMethodQuery(Qt::ImCursorPosition).toInt(), 5);
  QTRY_VERIFY(canvas.inputMethodQuery(Qt::ImCursorRectangle).toRectF().left() > cursor.left());
  sendIme(&canvas, QString(), {}, u"猫"_s);
  QTRY_COMPARE(canvas.inputMethodQuery(Qt::ImSurroundingText).toString(), u"hello猫"_s);
  // Scrolling moves the cursor rectangle with the page.
  const QRectF before = canvas.inputMethodQuery(Qt::ImCursorRectangle).toRectF();
  canvas.scrollBy(0, 40);
  QCOMPARE(canvas.inputMethodQuery(Qt::ImCursorRectangle).toRectF().top(), before.top() - 40);
}

void TestCanvas::accessibilityExposesTheDocumentText() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(fixture->canvas);
  QVERIFY(accessible != nullptr && accessible->isValid());
  QCOMPARE(accessible->role(), QAccessible::EditableText);
  QCOMPARE(accessible->text(QAccessible::Name), u"BayanDocs mock document"_s);
  const QAccessible::State state = accessible->state();
  QVERIFY(state.focusable && state.focused && state.editable && state.multiLine && state.selectableText);
  QVERIFY(accessible->parent() != nullptr);
  QAccessibleTextInterface *text = accessible->textInterface();
  QVERIFY(text != nullptr && accessible->editableTextInterface() != nullptr);
  const QString all = text->text(0, text->characterCount());
  QCOMPARE(all, accessible->text(QAccessible::Value));
  // Reading order: the heading first, one node per line, the table's cells included.
  int start = -1;
  int end = -1;
  QCOMPARE(text->textAtOffset(0, QAccessible::LineBoundary, &start, &end).trimmed(), u"BayanDocs mock document"_s);
  QVERIFY(all.contains(u"The box below is the editable line."_s));
  QVERIFY(all.contains(u"\nTypeScript\n"_s));
  QVERIFY(all.endsWith(u"This is the end of the mock document."_s));
  // The caret is in the editable line, which is empty.
  const int caret = text->cursorPosition();
  QCOMPARE(text->textAtOffset(caret, QAccessible::LineBoundary, &start, &end).trimmed(), QString());
  // Characters have screen rectangles inside the canvas; the caret's lies in the editable line.
  const QRect canvasRect = accessible->rect();
  QVERIFY(canvasRect.contains(text->characterRect(0).center()));
  QVERIFY(canvasRect.contains(text->characterRect(caret).center()));
  // Outside every page, in the margin around them, no character lies.
  QCOMPARE(text->offsetAtPoint(fixture->canvas->mapToGlobal(QPointF(2, 2)).toPoint()), -1);
}

void TestCanvas::accessibilityExposesEveryChildOfANodeLoadedInParts() {
  // A node with more children than one message holds (engine protocol §14.7 item 1): the canvas's accessibility interface, which screen
  // readers use through Qt's bridges, shows every child once the session has loaded the rest with children ranges. The stub has no tree of
  // its own, so the test answers query.a11y in its place, with a document of five paragraphs that the engine hands out in parts.
  QList<QJsonObject> queries;
  const auto observe = [&queries](bayan::Engine &engine) {
    engine.setSentObserverForTesting([&queries](const QJsonObject &envelope) {
      if (envelope.value(u"type"_s) == u"query.a11y"_s) {
        queries.append(envelope);
      }
    });
  };
  const auto fixture = openDocument(QSize(900, 700), QJsonObject{{u"test"_s, QJsonObject{{u"query_a11y"_s, u"ignore"_s}}}}, observe);
  if (!fixture) {
    QVERIFY2(!bayan::Engine::version().endsWith(u"-stub"_s), "the stub refused its query_a11y switch");
    QSKIP("Needs the stub's query_a11y test switch.");
  }
  bayan::Engine &engine = *fixture->engine;
  // Answers a query with the document node holding the children from start to end of its five.
  const auto answer = [&engine](const QJsonObject &query, int start, int end) {
    QJsonArray children;
    for (int index = start; index < end; ++index) {
      children.append(QJsonObject{{u"id"_s, index + 2}, {u"role"_s, u"paragraph"_s}, {u"text"_s, u"Paragraph %1"_s.arg(index)}});
    }
    const QJsonObject root{
        {u"id"_s, 1},          {u"role"_s, u"document"_s},   {u"name"_s, u"Five paragraphs"_s},
        {u"child_count"_s, 5}, {u"children_start"_s, start}, {u"children"_s, children},
    };
    const QJsonObject payload{
        {u"doc_id"_s, query.value(u"payload"_s).toObject().value(u"doc_id"_s)},
        {u"root"_s, root},
        {u"caret"_s, QJsonValue::Null},
    };
    return bayan::test::deliver(engine, QJsonObject{{u"v"_s, 1}, {u"re"_s, query.value(u"id"_s)}, {u"ok"_s, true}, {u"payload"_s, payload}},
                                u"query.a11y"_s);
  };
  const auto range = [](const QJsonObject &query) {
    const QJsonObject payload = query.value(u"payload"_s).toObject();
    return std::pair{payload.value(u"node"_s).toInteger(-1), payload.value(u"children"_s).toObject()};
  };
  const auto children = [](int start, int count) { return QJsonObject{{u"start"_s, start}, {u"count"_s, count}}; };
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(fixture->canvas);
  QVERIFY(accessible != nullptr && accessible->isValid());
  QAccessibleTextInterface *text = accessible->textInterface();
  QVERIFY(text != nullptr);
  const auto shown = [text] { return text->text(0, text->characterCount()); };

  // The whole tree first, with two of the five children.
  QTRY_COMPARE(queries.size(), 1);
  QCOMPARE(range(queries.at(0)).first, -1);
  QVERIFY(answer(queries.at(0), 0, 2));
  QTRY_COMPARE(shown(), u"Paragraph 0\nParagraph 1"_s);
  QCOMPARE(accessible->text(QAccessible::Name), u"Five paragraphs"_s);
  // The session asks for the other three; the engine fits one into its answer, and the session asks for the last two.
  QTRY_COMPARE(queries.size(), 2);
  QCOMPARE(range(queries.at(1)), std::pair(qint64{1}, children(2, 3)));
  QVERIFY(answer(queries.at(1), 2, 3));
  QTRY_COMPARE(queries.size(), 3);
  QCOMPARE(range(queries.at(2)), std::pair(qint64{1}, children(3, 2)));
  QTRY_COMPARE(shown(), u"Paragraph 0\nParagraph 1\nParagraph 2"_s);
  QVERIFY(answer(queries.at(2), 3, 5));
  QTRY_COMPARE(shown(), u"Paragraph 0\nParagraph 1\nParagraph 2\nParagraph 3\nParagraph 4"_s);
  QVERIFY(!fixture->session->loadingAccessibilityParts());
  // The tree is complete: nothing more is asked for.
  QTest::qWait(100);
  QCOMPARE(queries.size(), 3);
  engine.setSentObserverForTesting({});
}

void TestCanvas::accessibilityReportsTextAndCaretChanges() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(fixture->canvas);
  QVERIFY(accessible != nullptr);
  const int caret = accessible->textInterface()->cursorPosition();
  recordedEvents().clear();
  const QAccessible::UpdateHandler previous = QAccessible::installUpdateHandler(&recordEvent);
  typeText(fixture->window.get(), u"ok"_s);
  QTRY_COMPARE(accessible->textInterface()->cursorPosition(), caret + 2);
  QAccessible::installUpdateHandler(previous);
  QString inserted;
  bool caretMoved = false;
  for (const RecordedEvent &event : recordedEvents()) {
    if (event.type == QAccessible::TextUpdated) {
      QCOMPARE(event.position, caret + static_cast<int>(inserted.size()));
      QVERIFY(event.removed.isEmpty());
      inserted += event.inserted;
    }
    caretMoved = caretMoved || (event.type == QAccessible::TextCaretMoved && event.position == caret + 2);
  }
  QCOMPARE(inserted, u"ok"_s);
  QVERIFY(caretMoved);
}

void TestCanvas::accessibleEditingGoesThroughTheEngine() {
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(fixture->canvas);
  QVERIFY(accessible != nullptr);
  QAccessibleTextInterface *text = accessible->textInterface();
  QAccessibleEditableTextInterface *editable = accessible->editableTextInterface();
  const int caret = text->cursorPosition();
  editable->insertText(caret, u"dictated"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"dictated"_s);
  QTRY_COMPARE(text->cursorPosition(), caret + 8);
  editable->replaceText(caret + 5, caret + 8, u"ion"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"dictaion"_s);
  editable->deleteText(caret + 5, caret + 8);
  QTRY_COMPARE(editableText(*fixture->session), u"dicta"_s);
  // Replacing an empty range at the caret inserts.
  QTRY_COMPARE(text->cursorPosition(), caret + 5);
  editable->replaceText(caret + 5, caret + 5, u"te"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"dictate"_s);
  editable->deleteText(caret + 5, caret + 7);
  QTRY_COMPARE(editableText(*fixture->session), u"dicta"_s);
  // Text elsewhere (the heading) cannot be edited, and the engine is not asked.
  editable->deleteText(0, 4);
  editable->insertText(0, u"nope"_s);
  QTest::qWait(100);
  QCOMPARE(editableText(*fixture->session), u"dicta"_s);
  QVERIFY(text->text(0, 9) == u"BayanDocs"_s);
}

void TestCanvas::aReplacementIsOneMessageAlsoAcrossSurrogatePairs() {
  // AC-1: a replacement by an input method or through replaceText reaches the engine as one input.text with replace, which changes exactly
  // that range, also for characters outside the Basic Multilingual Plane, and no Backspace or Delete is sent for it (engine protocol
  // §14.4).
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  const auto *node = editableNode(fixture->session->accessibilityTree());
  QVERIFY(node != nullptr);
  const auto id = static_cast<qint64>(node->id);
  const auto replace = [id](const QString &text, int start, int end) {
    return QJsonObject{
        {u"type"_s, u"input.text"_s},
        {u"payload"_s, QJsonObject{{u"text"_s, text}, {u"replace"_s, QJsonObject{{u"node"_s, id}, {u"start"_s, start}, {u"end"_s, end}}}}},
    };
  };
  SentMessages sent(*fixture->engine);
  // An input method replaces the emoji before "b", the code units 1 and 2 of "a😀b", counting from the caret at 4.
  QVERIFY(setLine(*fixture, u"a😀b"_s, 4, 4));
  sent.clear();
  sendIme(fixture->canvas, QString(), {}, u"x"_s, -3, 2);
  QTRY_COMPARE(lineState(*fixture->session), (LineState{.text = u"axb"_s, .anchor = 2, .focus = 2}));
  QCOMPARE(sent.inputs(), QList<QJsonObject>{replace(u"x"_s, 1, 3)});
  // A replacement that ends inside the emoji takes the whole emoji, and puts an emoji in its place.
  QVERIFY(setLine(*fixture, u"a😀b"_s, 4, 4));
  sent.clear();
  sendIme(fixture->canvas, QString(), {}, u"🎉"_s, -2, 1);
  QTRY_COMPARE(lineState(*fixture->session), (LineState{.text = u"a🎉b"_s, .anchor = 3, .focus = 3}));
  QCOMPARE(sent.inputs(), QList<QJsonObject>{replace(u"🎉"_s, 1, 3)});
  // A screen reader's replaceText and deleteText, in the accessible text's offsets.
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(fixture->canvas);
  QVERIFY(accessible != nullptr && accessible->editableTextInterface() != nullptr);
  const int start = lineStart(*fixture);
  sent.clear();
  accessible->editableTextInterface()->replaceText(start + 1, start + 3, u"😀😀"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"a😀😀b"_s);
  accessible->editableTextInterface()->deleteText(start + 3, start + 6);
  QTRY_COMPARE(editableText(*fixture->session), u"a😀"_s);
  QCOMPARE(sent.inputs(), (QList<QJsonObject>{replace(u"😀😀"_s, 1, 3), replace(QString(), 3, 6)}));
}

void TestCanvas::deletingTheSelectedRangeNamesItsRange() {
  // A deletion of exactly the range that the engine has selected, forwards or backwards, still names its range (engine protocol §14.4):
  // the shell never leaves it to the engine's selection, and the engine removes it.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  const auto id = static_cast<qint64>(editableNode(fixture->session->accessibilityTree())->id);
  const QJsonObject deletion{
      {u"type"_s, u"input.text"_s},
      {u"payload"_s, QJsonObject{{u"text"_s, QString()}, {u"replace"_s, QJsonObject{{u"node"_s, id}, {u"start"_s, 1}, {u"end"_s, 4}}}}},
  };
  QAccessibleEditableTextInterface *editable = QAccessible::queryAccessibleInterface(fixture->canvas)->editableTextInterface();
  QVERIFY(editable != nullptr);
  SentMessages sent(*fixture->engine);
  for (const auto &[anchor, focus] : {std::pair(1, 4), std::pair(4, 1)}) {
    // A screen reader's deleteText, in the accessible text's offsets.
    QVERIFY(setLine(*fixture, u"hello"_s, anchor, focus));
    const int start = lineStart(*fixture);
    sent.clear();
    editable->deleteText(start + 1, start + 4);
    QTRY_COMPARE(lineState(*fixture->session), (LineState{.text = u"ho"_s, .anchor = 1, .focus = 1}));
    QCOMPARE(sent.inputs(), QList<QJsonObject>{deletion});
    // An input method's replacement with no text, counted from the caret, which is the selection's focus.
    QVERIFY(setLine(*fixture, u"hello"_s, anchor, focus));
    sent.clear();
    sendIme(fixture->canvas, QString(), {}, QString(), 1 - focus, 3);
    QTRY_COMPARE(lineState(*fixture->session), (LineState{.text = u"ho"_s, .anchor = 1, .focus = 1}));
    QCOMPARE(sent.inputs(), QList<QJsonObject>{deletion});
  }
}

void TestCanvas::caretAndSelectionGoThroughTheEngine() {
  // AC-2: setting the caret or a selection through Qt's text interface reaches the engine as input.select, and the interface, the input
  // method and the screen readers' events report the engine's selection afterwards (engine protocol §14.4, §14.7 item 2).
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  typeText(fixture->window.get(), u"hello"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"hello"_s);
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(&canvas);
  QVERIFY(accessible != nullptr);
  QAccessibleTextInterface *text = accessible->textInterface();
  const int start = lineStart(*fixture);
  const auto id = static_cast<qint64>(editableNode(fixture->session->accessibilityTree())->id);
  const auto select = [id](int anchor, int focus) {
    const QJsonObject from{{u"node"_s, id}, {u"offset"_s, anchor}};
    const QJsonObject to{{u"node"_s, id}, {u"offset"_s, focus}};
    return QJsonObject{{u"type"_s, u"input.select"_s}, {u"payload"_s, QJsonObject{{u"anchor"_s, from}, {u"focus"_s, to}}}};
  };
  SentMessages sent(*fixture->engine);
  recordedEvents().clear();
  const QAccessible::UpdateHandler previous = QAccessible::installUpdateHandler(&recordEvent);

  text->setCursorPosition(start + 1);
  QTRY_COMPARE(text->cursorPosition(), start + 1);
  QCOMPARE(text->selectionCount(), 0);
  text->setSelection(0, start + 1, start + 4);
  QTRY_COMPARE(text->selectionCount(), 1);
  int from = -1;
  int to = -1;
  text->selection(0, &from, &to);
  QCOMPARE(std::pair(from, to), std::pair(start + 1, start + 4));
  QCOMPARE(text->cursorPosition(), start + 4);
  QCOMPARE(lineState(*fixture->session), (LineState{.text = u"hello"_s, .anchor = 1, .focus = 4}));
  // The input method sees the selection too.
  QCOMPARE(canvas.inputMethodQuery(Qt::ImAnchorPosition).toInt(), 1);
  QCOMPARE(canvas.inputMethodQuery(Qt::ImCursorPosition).toInt(), 4);
  QCOMPARE(canvas.inputMethodQuery(Qt::ImCurrentSelection).toString(), u"ell"_s);
  // A selection backwards keeps its direction: the caret goes to its focus, the start.
  text->addSelection(start + 4, start + 2);
  QTRY_COMPARE(text->cursorPosition(), start + 2);
  text->selection(0, &from, &to);
  QCOMPARE(std::pair(from, to), std::pair(start + 2, start + 4));
  // Removing the selection leaves the caret where it was.
  text->removeSelection(0);
  QTRY_COMPARE(text->selectionCount(), 0);
  QCOMPARE(text->cursorPosition(), start + 2);
  QAccessible::installUpdateHandler(previous);
  QCOMPARE(sent.of({u"input.select"_s}), (QList<QJsonObject>{select(1, 1), select(1, 4), select(4, 2), select(2, 2)}));
  QVERIFY(
      std::ranges::any_of(recordedEvents(), [](const RecordedEvent &event) { return event.type == QAccessible::TextSelectionChanged; }));
  // Typing replaces a selection the interface made.
  text->setSelection(0, start, start + 5);
  QTRY_COMPARE(text->selectionCount(), 1);
  typeText(fixture->window.get(), u"x"_s);
  QTRY_COMPARE(lineState(*fixture->session), (LineState{.text = u"x"_s, .anchor = 1, .focus = 1}));
}

void TestCanvas::offsetAtPointAgreesWithTheEnginesHitTest() {
  // AC-3: offsetAtPoint gives the character whose box holds the point and -1 elsewhere, from the accessibility tree's character boxes,
  // and agrees with query.hit's character for the same points (engine protocol §14.4).
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  bayan::DocumentCanvas &canvas = *fixture->canvas;
  QVERIFY(setLine(*fixture, u"ab😀 كتاب cd"_s, 0, 0));
  QAccessibleTextInterface *text = QAccessible::queryAccessibleInterface(&canvas)->textInterface();
  std::map<qint64, std::optional<bayan::protocol::Hit>> answers;
  QObject::connect(fixture->session.get(), &bayan::DocumentSession::hitAnswered, fixture->session.get(),
                   [&answers](qint64 request, const std::optional<bayan::protocol::Hit> &hit) { answers.emplace(request, hit); });
  // The engine's answer for a point of the canvas, as an offset of the accessible text: the character whose box holds it, or -1.
  const auto engineCharacter = [&](QPointF itemPoint) {
    const qint64 request = fixture->session->queryHit(canvas.geometry().viewPoint(itemPoint));
    if (request <= 0 || !QTest::qWaitFor([&] { return answers.contains(request); })) {
      return -2;
    }
    const auto hit = answers.at(request);
    return hit && hit->character ? canvas.accessibleText().offsetOf(hit->node, *hit->character).value_or(-3) : -1;
  };
  // Points in and around characters of every node with text: the middle of a box, just inside and just outside its edges, in BLU from the
  // engine's own boxes, and whole pixels for offsetAtPoint, which Qt gives in screen coordinates.
  const bayan::AccessibleText &all = canvas.accessibleText();
  int checked = 0;
  int onCharacters = 0;
  for (const bayan::AccessibleText::Segment &segment : all.segments()) {
    if (!segment.bounds || segment.chars.empty()) {
      continue;
    }
    const int page = segment.bounds->page;
    for (const std::size_t index : {std::size_t{0}, segment.chars.size() / 2, segment.chars.size() - 1}) {
      const bayan::protocol::BluRect box = segment.chars.at(index).rect;
      const QRectF item = canvas.itemRectFor(page, box).value_or(QRectF());
      QVERIFY(!item.isEmpty());
      // Whole pixels of the screen through offsetAtPoint, as screen readers ask; at a fractional scale such a point is no whole pixel of
      // the canvas, so the engine is asked about the canvas's point that it is.
      for (const QPointF point :
           {item.center(), QPointF(item.center().x(), item.top() - 3), QPointF(item.right() + 40, item.center().y())}) {
        const QPoint screen = canvas.mapToGlobal(point).toPoint();
        const int expected = engineCharacter(canvas.mapFromGlobal(QPointF(screen)));
        QCOMPARE(text->offsetAtPoint(screen), expected);
        onCharacters += expected >= 0 ? 1 : 0;
        ++checked;
      }
      // The exact edges, in BLU: a box holds its left and top edges, not its right and bottom ones. The point of the canvas whose view
      // point the engine converts back into exactly this point of the page.
      const double perBlu = canvas.zoom() / static_cast<double>(bayan::protocol::kBluPerDip);
      const auto at = [&](qint64 x, qint64 y) {
        const bayan::protocol::Page &shown = fixture->session->pages().at(static_cast<std::size_t>(page));
        return canvas.geometry().origin() + QPointF(static_cast<double>(shown.x + x) * perBlu, static_cast<double>(shown.y + y) * perBlu);
      };
      for (const QPointF point :
           {at(box.x, box.y), at(box.right(), box.y), at(box.x, box.bottom()), at(box.right() - 1, box.bottom() - 1)}) {
        QCOMPARE(canvas.characterAt(point), engineCharacter(point));
        ++checked;
      }
    }
  }
  // Outside every page and between pages there is no character, nor before the engine knew where anything is.
  for (const QPointF point : {QPointF(2, 2), QPointF(canvas.width() - 2, 2)}) {
    QCOMPARE(text->offsetAtPoint(canvas.mapToGlobal(point).toPoint()), -1);
    QCOMPARE(engineCharacter(point), -1);
  }
  QVERIFY2(checked >= 100 && onCharacters >= 30, qPrintable(u"%1 points, %2 on characters"_s.arg(checked).arg(onCharacters)));
}

void TestCanvas::accessibleTextHasTheEnginesLanguagesDirectionsAndLines() {
  // AC-5: Qt's text attributes and line boundaries for the mock document's Arabic paragraph (node 35) report rtl, its language and its
  // run in another language, and its lines as line_starts gives them (engine protocol §14.7 item 2).
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  // The node as the engine describes it: Arabic, right to left, with an English run from 52 to 64 and lines starting at 0 and 84.
  const std::optional<bayan::protocol::AccessibleTree> &tree = fixture->session->accessibilityTree();
  if (!tree) {
    QFAIL("the engine sent no accessibility tree");
  }
  const bayan::protocol::AccessibleNode *arabic = tree->find(35);
  QVERIFY(arabic != nullptr);
  QCOMPARE(arabic->lang, u"ar"_s);
  QVERIFY(arabic->dir == bayan::protocol::TextDirection::Rtl);
  QCOMPARE(arabic->runs,
           (std::vector<bayan::protocol::TextRun>{{.start = 52, .end = 64, .lang = u"en"_s, .dir = bayan::protocol::TextDirection::Ltr}}));
  QCOMPARE(arabic->lineStarts, (std::vector<int>{0, 84}));
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(fixture->canvas);
  QAccessibleTextInterface *text = accessible->textInterface();
  const bayan::AccessibleText::Segment *segment = fixture->canvas->accessibleText().segmentOf(35);
  QVERIFY(segment != nullptr);
  const int base = segment->start;
  const QString all = text->text(0, text->characterCount());
  int start = -1;
  int end = -1;
  // Arabic up to the run, the run in English, then Arabic again.
  QCOMPARE(text->attributes(base, &start, &end), u"language:ar;writing-mode:rl;"_s);
  QCOMPARE(std::pair(start, end), std::pair(base, base + 52));
  QCOMPARE(text->attributes(base + 60, &start, &end), u"language:en;writing-mode:lr;"_s);
  QCOMPARE(std::pair(start, end), std::pair(base + 52, base + 64));
  QCOMPARE(text->attributes(base + 64, &start, &end), u"language:ar;writing-mode:rl;"_s);
  QVERIFY(start == base + 64 && end > base + 64 && end <= segment->end() + 1);
  // The document is English, left to right, the direction of every node that sets none, and the language of the canvas as an object.
  QCOMPARE(text->attributes(0, &start, &end), u"language:en;writing-mode:lr;"_s);
  QCOMPARE(accessible->attributesInterface()->attributeKeys(), QList<QAccessible::Attribute>{QAccessible::Attribute::Locale});
  QCOMPARE(accessible->attributesInterface()->attributeValue(QAccessible::Attribute::Locale).toLocale(), QLocale(u"en"_s));
  // Lines where line_starts puts them, the second holding the line break after the paragraph.
  QCOMPARE(text->textAtOffset(base + 10, QAccessible::LineBoundary, &start, &end), all.mid(base, 84));
  QCOMPARE(std::pair(start, end), std::pair(base, base + 84));
  QCOMPARE(text->textAtOffset(base + 84, QAccessible::LineBoundary, &start, &end), all.mid(base + 84, segment->end() + 1 - base - 84));
  QCOMPARE(std::pair(start, end), std::pair(base + 84, segment->end() + 1));
  QCOMPARE(text->textAfterOffset(base, QAccessible::LineBoundary, &start, &end), all.mid(base + 84, segment->end() + 1 - base - 84));
  QCOMPARE(text->textBeforeOffset(base + 84, QAccessible::LineBoundary, &start, &end), all.mid(base, 84));
  QCOMPARE(std::pair(start, end), std::pair(base, base + 84));
}

void TestCanvas::textInputConformanceCasesGoThroughQtsInterfaces() {
  // AC-6: the shell cases of text-input.json (engine protocol §15), each a platform's edit through Qt's own interfaces (the text and
  // editable-text interfaces, an input-method event), against the real engine: the shell sends exactly the case's message, and the engine
  // shows the case's text and selection afterwards. unit.conformance checks the message of every case without an engine.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(fixture->canvas);
  QAccessibleTextInterface *text = accessible->textInterface();
  QAccessibleEditableTextInterface *editable = accessible->editableTextInterface();
  SentMessages sent(*fixture->engine);
  int run = 0;
  for (const auto &value : conformanceCases(u"text-input"_s)) {
    const QJsonObject testCase = value.toObject();
    const QJsonArray parties = testCase.value(u"for"_s).toArray();
    if (!parties.contains(QJsonValue(u"shell"_s))) {
      continue;
    }
    const QString id = testCase.value(u"id"_s).toString();
    const QJsonObject before = testCase.value(u"before"_s).toObject();
    QVERIFY2(!before.contains(u"composition"_s), qPrintable(id + u": a composition, which this test does not set up"_s));
    QCOMPARE(before.value(u"node"_s).toInteger(), static_cast<qint64>(editableNode(fixture->session->accessibilityTree())->id));
    const QString initial = before.value(u"text"_s).toString();
    const int focus = before.value(u"focus"_s).toInt(static_cast<int>(initial.size()));
    const int anchor = before.value(u"anchor"_s).toInt(focus);
    QVERIFY2(setLine(*fixture, initial, anchor, focus), qPrintable(id));
    const int start = lineStart(*fixture);
    sent.clear();
    const QJsonObject platform = testCase.value(u"platform"_s).toObject();
    const QString newText = platform.value(u"text"_s).toString();
    if (const QJsonObject range = platform.value(u"replace"_s).toObject(); !range.isEmpty()) {
      editable->replaceText(start + range.value(u"start"_s).toInt(), start + range.value(u"end"_s).toInt(), newText);
    } else if (const QJsonObject fromCaret = platform.value(u"replace_from_caret"_s).toObject(); !fromCaret.isEmpty()) {
      sendIme(fixture->canvas, QString(), {}, newText, fromCaret.value(u"from"_s).toInt(), fromCaret.value(u"length"_s).toInt());
    } else if (platform.contains(u"insert"_s)) {
      editable->insertText(start + platform.value(u"insert"_s).toInt(), newText);
    } else if (const QJsonObject deletion = platform.value(u"delete"_s).toObject(); !deletion.isEmpty()) {
      editable->deleteText(start + deletion.value(u"start"_s).toInt(), start + deletion.value(u"end"_s).toInt());
    } else if (const QJsonObject selection = platform.value(u"select"_s).toObject(); !selection.isEmpty()) {
      text->setSelection(0, start + selection.value(u"anchor"_s).toInt(), start + selection.value(u"focus"_s).toInt());
    } else if (platform.contains(u"caret"_s)) {
      text->setCursorPosition(start + platform.value(u"caret"_s).toInt());
    } else {
      QFAIL(qPrintable(id + u": a platform edit that this test does not know"_s));
    }
    QCOMPARE(sent.inputs(), QList<QJsonObject>{testCase.value(u"send"_s).toObject()});
    const QJsonObject expected = testCase.value(u"expect"_s).toObject();
    const LineState wanted{
        .text = expected.value(u"text"_s).toString(),
        .anchor = expected.value(u"anchor"_s).toInt(),
        .focus = expected.value(u"focus"_s).toInt(),
    };
    QTRY_COMPARE(lineState(*fixture->session), wanted);
    ++run;
  }
  QCOMPARE(run, 7);
}

void TestCanvas::pasteReadsOnlyTheFormatsBothSidesList() {
  // AC-4, paste: the clipboard key and the command edit.paste send the clipboard's bytes for the formats that the shell and the engine
  // both list, text/plain, as raw UTF-8; the clipboard is asked for nothing else, so neither its HTML nor the PNG image that Qt makes by
  // decoding a Windows bitmap is read or passed on (engine protocol §14.5). Works with either engine.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  QCOMPARE(fixture->session->engineClipboardFormats(), QStringList{u"text/plain"_s});
  SentMessages sent(*fixture->engine);
  const QString pasted = u"héllo ✓ 😀"_s;
  const auto paste = [&fixture](bool withKey) {
    if (withKey) {
      QTest::keyClick(fixture->window.get(), Qt::Key_V, Qt::ControlModifier);
    } else {
      QVERIFY(fixture->session->carryOut(u"edit.paste"_s));
    }
  };
  for (const bool withKey : {true, false}) {
    const auto asked = offerOnTheClipboard(pasted);
    sent.clear();
    paste(withKey);
    const QList<QJsonObject> inputs = sent.inputs();
    QCOMPARE(inputs.size(), 1);
    QCOMPARE(inputs.at(0).value(u"type"_s), u"input.paste"_s);
    const QJsonArray items = inputs.at(0).value(u"payload"_s).toObject().value(u"items"_s).toArray();
    QCOMPARE(items.size(), 1);
    QCOMPARE(items.at(0).toObject().value(u"mime"_s), u"text/plain"_s);
    QCOMPARE(sent.pastedBytes(items.at(0).toObject()), pasted.toUtf8());
    QCOMPARE(*asked, QStringList{u"text/plain"_s});
  }
  if (fixture->hasMockDocument()) {
    QTRY_COMPARE(editableText(*fixture->session), pasted + pasted);
  } else {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
  }
}

void TestCanvas::pasteReadsNothingWithoutAFormatInCommon() {
  // The stub's switch makes the engine list formats that the shell does not exchange (the shell lists text/plain only): an image/png that
  // Qt would make by decoding a Windows bitmap and HTML that it would cut out of CF_HTML are never asked for, and with no format in common
  // the clipboard is not read at all and nothing is sent (engine protocol §14.5).
  for (const QJsonArray &formats : {QJsonArray{u"image/png"_s, u"text/html"_s}, QJsonArray{u"image/png"_s, u"text/plain"_s}}) {
    const auto fixture = openDocument(QSize(900, 700), QJsonObject{{u"test"_s, QJsonObject{{u"clipboard_formats"_s, formats}}}});
    if (!fixture) {
      QVERIFY2(!bayan::Engine::version().endsWith(u"-stub"_s), "the stub refused its clipboard_formats switch");
      QSKIP("Needs the stub's clipboard_formats test switch.");
    }
    SentMessages sent(*fixture->engine);
    const auto asked = offerOnTheClipboard(u"text"_s);
    QTest::keyClick(fixture->window.get(), Qt::Key_V, Qt::ControlModifier);
    const bool common = formats.contains(QJsonValue(u"text/plain"_s));
    QCOMPARE(*asked, common ? QStringList{u"text/plain"_s} : QStringList());
    QCOMPARE(sent.of({u"input.paste"_s}).size(), common ? 1 : 0);
    // Without a format in common, a copy or a cut is not even asked for: a cut would delete what the shell could not put on the clipboard.
    sent.clear();
    QTest::keyClick(fixture->window.get(), Qt::Key_X, Qt::ControlModifier);
    QCOMPARE(sent.of({u"clipboard.copy"_s}).size(), common ? 1 : 0);
  }
}

void TestCanvas::onlyTheReservedClipboardKeysAreTheShells() {
  // Qt's sequences for copy, cut and paste (QKeySequence::Copy, Cut and Paste, from the platform theme's keyboard scheme) match more
  // presses than the manifest reserves for the shell: the Copy, Cut and Paste keys of some keyboards in every scheme, and in Qt 6.12's
  // macOS and X11 schemes also Control+K and Control+Y, or Control+Shift+Insert, F16, F18 and F20. Only a press that the manifest reserves
  // copies, cuts or pastes (engine protocol §14.5); for every other one the shell sends no clipboard.copy or input.paste and does not read
  // the clipboard, and the press follows the engine's key rule (§14.3). The test presses the bindings of every scheme, because the tests'
  // platform plugin need not use this platform's scheme. Works with either engine.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  QTRY_VERIFY(!fixture->session->keyBindings().manifest().reservedKeys.empty());
  QTest::qWait(300); // Lets a view.set scheduled while the document opened go out first.
  // The clipboard keys that v1's manifests reserve for this platform (keys.json), as Qt reports them: on macOS, Qt's Control is Command.
  QList<QKeyCombination> reserved{Qt::CTRL | Qt::Key_C, Qt::CTRL | Qt::Key_X, Qt::CTRL | Qt::Key_V};
#ifndef Q_OS_MACOS
  reserved += {Qt::CTRL | Qt::Key_Insert, Qt::SHIFT | Qt::Key_Insert, Qt::SHIFT | Qt::Key_Delete};
#endif
  // Every binding of Qt 6.12's Copy, Cut and Paste sequences in any keyboard scheme (qplatformtheme.cpp, lines 205 to 219).
  struct Press {
    QKeyCombination combination;
    QKeySequence::StandardKey standard;
    QString action;
  };
  const std::vector<Press> presses{
      {.combination = Qt::CTRL | Qt::Key_C, .standard = QKeySequence::Copy, .action = u"copy"_s},
      {.combination = Qt::CTRL | Qt::Key_Insert, .standard = QKeySequence::Copy, .action = u"copy"_s},
      {.combination = QKeyCombination(Qt::Key_F16), .standard = QKeySequence::Copy, .action = u"copy"_s},
      {.combination = QKeyCombination(Qt::Key_Copy), .standard = QKeySequence::Copy, .action = u"copy"_s},
      {.combination = Qt::CTRL | Qt::Key_X, .standard = QKeySequence::Cut, .action = u"cut"_s},
      {.combination = Qt::SHIFT | Qt::Key_Delete, .standard = QKeySequence::Cut, .action = u"cut"_s},
      {.combination = QKeyCombination(Qt::Key_F20), .standard = QKeySequence::Cut, .action = u"cut"_s},
      {.combination = Qt::META | Qt::Key_K, .standard = QKeySequence::Cut, .action = u"cut"_s},
      {.combination = QKeyCombination(Qt::Key_Cut), .standard = QKeySequence::Cut, .action = u"cut"_s},
      {.combination = Qt::CTRL | Qt::Key_V, .standard = QKeySequence::Paste, .action = u"paste"_s},
      {.combination = Qt::SHIFT | Qt::Key_Insert, .standard = QKeySequence::Paste, .action = u"paste"_s},
      {.combination = Qt::CTRL | Qt::SHIFT | Qt::Key_Insert, .standard = QKeySequence::Paste, .action = u"paste"_s},
      {.combination = QKeyCombination(Qt::Key_F18), .standard = QKeySequence::Paste, .action = u"paste"_s},
      {.combination = Qt::META | Qt::Key_Y, .standard = QKeySequence::Paste, .action = u"paste"_s},
      {.combination = QKeyCombination(Qt::Key_Paste), .standard = QKeySequence::Paste, .action = u"paste"_s},
  };
  // The tests' platform matches no other press with these sequences.
  for (const QKeySequence::StandardKey standard : {QKeySequence::Copy, QKeySequence::Cut, QKeySequence::Paste}) {
    for (const QKeySequence &sequence : QKeySequence::keyBindings(standard)) {
      const auto listed = [&sequence, standard](const Press &press) {
        return press.standard == standard && QKeySequence(press.combination) == sequence;
      };
      QVERIFY2(std::ranges::any_of(presses, listed), qPrintable(sequence.toString()));
    }
  }
  SentMessages sent(*fixture->engine);
  QSet<QString> carriedOut;
  int extras = 0;
  for (const Press &press : presses) {
    const QString name = QKeySequence(press.combination).toString();
    // The shell's when the manifest reserves the press and this platform's sequence matches it.
    const bool shells =
        reserved.contains(press.combination) && QKeySequence::keyBindings(press.standard).contains(QKeySequence(press.combination));
    const auto asked = offerOnTheClipboard(u"text"_s);
    sent.clear();
    // Without text, as the canvas names a key from its code then: keyClick asks QtTest for the text of keys like Copy, which have none.
    QTest::sendKeyEvent(QTest::Click, fixture->window.get(), press.combination.key(), QString(), press.combination.keyboardModifiers());
    const QList<QJsonObject> clipboard = sent.of({u"clipboard.copy"_s, u"input.paste"_s});
    if (!shells) {
      QVERIFY2(clipboard.isEmpty() && asked->isEmpty(), qPrintable(name));
      ++extras;
      continue;
    }
    if (press.action == u"paste"_s) {
      QVERIFY2(clipboard.size() == 1 && clipboard.constFirst().value(u"type"_s) == u"input.paste"_s, qPrintable(name));
      QVERIFY2(*asked == QStringList{u"text/plain"_s}, qPrintable(name));
    } else {
      const QJsonObject copy{{u"type"_s, u"clipboard.copy"_s}, {u"payload"_s, QJsonObject{{u"cut"_s, press.action == u"cut"_s}}}};
      QVERIFY2(clipboard == QList<QJsonObject>{copy}, qPrintable(name));
      QVERIFY2(asked->isEmpty(), qPrintable(name));
    }
    carriedOut.insert(press.action);
  }
  QCOMPARE(carriedOut, (QSet<QString>{u"copy"_s, u"cut"_s, u"paste"_s}));
  QVERIFY(extras >= 9);
}

void TestCanvas::copyAndCutWriteTheEnginesBytes() {
  // AC-4, copy and cut: the clipboard keys and the commands edit.copy and edit.cut send clipboard.copy, and the shell writes the reply's
  // items to the platform's clipboard as raw bytes, for the formats both sides list only, and releases every blob of the reply (engine
  // protocol §14.5). The stub's switch gives the reply's items.
  const QJsonArray items{
      QJsonObject{{u"mime"_s, u"text/html"_s}, {u"text"_s, u"<p>copied</p>"_s}},
      QJsonObject{{u"mime"_s, u"text/plain"_s}, {u"text"_s, u"copied ✓ 😀"_s}},
      QJsonObject{{u"mime"_s, u"text/plain"_s}, {u"text"_s, u"a second text, which is not read"_s}},
  };
  const auto fixture = openDocument(QSize(900, 700), QJsonObject{{u"test"_s, QJsonObject{{u"clipboard_copy"_s, items}}}});
  if (!fixture) {
    QVERIFY2(!bayan::Engine::version().endsWith(u"-stub"_s), "the stub refused its clipboard_copy switch");
    QSKIP("Needs the stub's clipboard_copy test switch.");
  }
  // The blobs of each reply, which must be gone once the session has handled it.
  QList<bayan::BlobId> replyBlobs;
  QObject::connect(fixture->engine.get(), &bayan::Engine::replyReceived, fixture->engine.get(),
                   [&replyBlobs](qint64 /*request*/, bool ok, const QJsonObject &payload, const QJsonObject & /*error*/) {
                     for (const auto &item : ok ? payload.value(u"items"_s).toArray() : QJsonArray()) {
                       replyBlobs.append(static_cast<bayan::BlobId>(item.toObject().value(u"blob"_s).toInteger(0)));
                     }
                   });
  SentMessages sent(*fixture->engine);
  const QList<std::pair<std::function<void()>, bool>> actions{
      {[&fixture] { QTest::keyClick(fixture->window.get(), Qt::Key_C, Qt::ControlModifier); }, false},
      {[&fixture] { QTest::keyClick(fixture->window.get(), Qt::Key_X, Qt::ControlModifier); }, true},
      {[&fixture] { QVERIFY(fixture->session->carryOut(u"edit.copy"_s)); }, false},
      {[&fixture] { QVERIFY(fixture->session->carryOut(u"edit.cut"_s)); }, true},
  };
  for (const auto &[action, cut] : actions) {
    QGuiApplication::clipboard()->clear();
    sent.clear();
    replyBlobs.clear();
    action();
    const QJsonObject copy{{u"type"_s, u"clipboard.copy"_s}, {u"payload"_s, QJsonObject{{u"cut"_s, cut}}}};
    QCOMPARE(sent.of({u"clipboard.copy"_s}), QList<QJsonObject>{copy});
    QTRY_COMPARE(replyBlobs.size(), 3);
    QTRY_COMPARE(QGuiApplication::clipboard()->mimeData()->formats(), QStringList{u"text/plain"_s});
    QCOMPARE(QGuiApplication::clipboard()->mimeData()->data(u"text/plain"_s), u"copied ✓ 😀"_s.toUtf8());
    for (const bayan::BlobId blob : replyBlobs) {
      QVERIFY2(!fixture->engine->blob(blob).has_value(), "a blob of the reply was not released");
    }
  }
  QVERIFY(sent.of({u"input.key"_s}).isEmpty());
}

void TestCanvas::copyCutAndPasteReachTheEnginesText() {
  // AC-4 against the real engine: the selection made with Shift and the arrows is copied, cut and pasted as plain text in UTF-8 through
  // the platform's clipboard, from the keys and from the commands; a copy with nothing selected leaves the clipboard as it was.
  const auto fixture = openDocument();
  QVERIFY(fixture);
  if (!fixture->hasMockDocument()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    QSKIP("Needs the mock document of the real engine (BAYAN_ENGINE=sdk).");
  }
  QWindow *window = fixture->window.get();
  typeText(window, u"hello world"_s);
  QTRY_COMPARE(editableText(*fixture->session), u"hello world"_s);
  QGuiApplication::clipboard()->setText(u"before"_s);
  QTest::keyClick(window, Qt::Key_C, Qt::ControlModifier);
  QTest::qWait(100);
  QCOMPARE(QGuiApplication::clipboard()->text(), u"before"_s);
  for (int i = 0; i < 5; ++i) {
    QTest::keyClick(window, Qt::Key_Left, Qt::ShiftModifier);
  }
  QTRY_COMPARE(lineState(*fixture->session), (LineState{.text = u"hello world"_s, .anchor = 11, .focus = 6}));
  QTest::keyClick(window, Qt::Key_C, Qt::ControlModifier);
  QTRY_COMPARE(QGuiApplication::clipboard()->text(), u"world"_s);
  QVERIFY(fixture->session->carryOut(u"edit.cut"_s));
  QTRY_COMPARE(lineState(*fixture->session), (LineState{.text = u"hello "_s, .anchor = 6, .focus = 6}));
  QCOMPARE(QGuiApplication::clipboard()->text(), u"world"_s);
  QTest::keyClick(window, Qt::Key_Home);
  QTest::keyClick(window, Qt::Key_V, Qt::ControlModifier);
  QTRY_COMPARE(editableText(*fixture->session), u"worldhello "_s);
  QGuiApplication::clipboard()->setText(u"→ 😀"_s);
  QVERIFY(fixture->session->carryOut(u"edit.paste"_s));
  QTRY_COMPARE(editableText(*fixture->session), u"world→ 😀hello "_s);
}

void TestCanvas::destroyingTheWindowWhileTilesRenderIsSafe() {
  // The tile thread is busy rendering when the window and its canvas go away: the canvas stops the thread before the engine is destroyed.
  // Sanitizer builds turn any mistake here into a failure.
  for (int round = 0; round < 5; ++round) {
    auto engine = bayan::Engine::create();
    QVERIFY(engine);
    bayan::DocumentSession session(*engine);
    auto window = std::make_unique<QQuickWindow>();
    window->resize(800, 600);
    auto *canvas = new bayan::DocumentCanvas(window->contentItem()); // NOLINT(cppcoreguidelines-owning-memory): a child item.
    canvas->setSize(QSizeF(800, 600));
    canvas->setTileSize(64);
    canvas->setSession(&session);
    window->show();
    session.start();
    QTRY_VERIFY(session.status() == bayan::DocumentSession::Status::Ready);
    QTest::qWait(round * 5);
    window.reset();
  }
}

QTEST_MAIN(TestCanvas)
#include "tst_canvas.moc"
