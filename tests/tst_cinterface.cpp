// Tests of the engine's C interface (bayan_ffi.h) itself, against the engine the build links: the stub (BAYAN_ENGINE=stub) or the real
// engine of bayan-core's C SDK (BAYAN_ENGINE=sdk). They call the C functions directly, with a callback of their own, to check what
// bayan_ffi.h documents, which the stub must do as the real engine does: bayan_render_tile returns BAYAN_STATUS_WRONG_THREAD inside any
// engine's callback, renders the tile after the messages posted before it and reports the render revision it shows, an engine freed from
// inside its own callback delivers nothing more, and an engine whose restarts are used up has stopped, already when the messages that say
// so arrive (engine protocol §14.2). They also check every message the engine sends in a conversation that reaches every kind of message it
// has against the protocol's JSON Schema: for the stub, that it sends only messages the real engine could send; for the real engine, that
// the tests' checker accepts what the engine really sends.

#include "bayan_ffi.h"
#include "protocolschema.h"

#include <QtCore/QByteArray>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QScopeGuard>
#include <QtCore/QSet>
#include <QtTest/QTest>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

using namespace Qt::StringLiterals;
using namespace std::chrono_literals;

namespace {

bool isStub() { return QString::fromUtf8(bayan_version()).endsWith(u"-stub"_s); }

// Whether the run must have the real engine's mock document (see tst_documentsession.cpp).
bool mockDocumentRequired() { return qEnvironmentVariableIsSet("BAYAN_REQUIRE_MOCK_DOCUMENT"); }

const std::uint8_t *bytesOf(const QByteArray &data) {
  return reinterpret_cast<const std::uint8_t *>(data.constData()); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): C passes bytes.
}

QByteArray compact(const QJsonObject &object) { return QJsonDocument(object).toJson(QJsonDocument::Compact); }

// A render.tile request for the top-left square inch of the first page of document 1, the first document an engine opens.
QJsonObject tileRequest() {
  constexpr qint64 kInch = 1'828'800;
  return QJsonObject{
      {u"doc_id"_s, 1},
      {u"page"_s, 0},
      {u"rect"_s, QJsonObject{{u"x"_s, 0}, {u"y"_s, 0}, {u"width"_s, kInch}, {u"height"_s, kInch}}},
      {u"zoom"_s, 1.0},
      {u"device_scale"_s, 1.0},
      {u"mode"_s, u"interactive"_s},
  };
}

// Renders the tile of tileRequest(), 8 × 8 pixels, and returns the status; revision, if given, receives the render revision it shows.
BayanStatus renderTile(BayanEngine *engine, std::uint64_t *revision = nullptr) {
  constexpr std::uint32_t kSide = 8;
  std::vector<std::uint8_t> pixels(std::size_t{kSide} * kSide * 4);
  const QByteArray request = compact(tileRequest());
  return bayan_render_tile(engine, bytesOf(request), static_cast<std::size_t>(request.size()), pixels.data(), pixels.size(), kSide, kSide,
                           std::size_t{kSide} * 4, revision);
}

QJsonObject helloPayload() { return QJsonObject{{u"protocol_versions"_s, QJsonArray{1}}}; }

// A view.set of document 1 in a mode, at zoom 1.
QJsonObject viewIn(const QString &mode) {
  const QJsonObject viewport{{u"x"_s, 0}, {u"y"_s, 0}, {u"width"_s, 800}, {u"height"_s, 600}};
  return QJsonObject{
      {u"doc_id"_s, 1},         {u"viewport"_s, viewport}, {u"zoom"_s, 1.0},
      {u"device_scale"_s, 1.0}, {u"mode"_s, mode},         {u"show_formatting_marks"_s, false},
  };
}

// The configuration that lets diag.panic make the engine fail, with, for the stub, the restart values that the real engine's binding gives
// four failures within ten minutes: the stub counts nothing (engine protocol §14.2).
QJsonObject allowPanic() {
  QJsonObject test{{u"allow_panic"_s, true}};
  if (isStub()) {
    const auto restart = [](int number) { return QJsonObject{{u"number"_s, number}, {u"limit"_s, 3}}; };
    test.insert(u"restarts"_s, QJsonArray{restart(1), restart(2), restart(3), QJsonValue::Null});
  }
  return QJsonObject{{u"test"_s, test}};
}

// The identifier of the view.set request in freeingInsideTheCallbackDeliversNothingMore, after hello (1) and doc.open (2).
constexpr qint64 kViewRequest = 3;

// An engine created through the C interface, with a callback that keeps every message it receives. A test can also run code of its own
// inside the callback (onMessage), on the engine thread.
class RawEngine {
public:
  explicit RawEngine(const QJsonObject &config = {}) {
    const QByteArray json = compact(config);
    engine_ = bayan_engine_new(bytesOf(json), static_cast<std::size_t>(json.size()));
    if (engine_ != nullptr && bayan_engine_set_callback(engine_, &RawEngine::callback, this) != BAYAN_STATUS_OK) {
      bayan_engine_free(engine_);
      engine_ = nullptr;
    }
  }
  ~RawEngine() {
    if (!freedInCallback_) {
      bayan_engine_free(engine_);
    }
  }
  RawEngine(const RawEngine &) = delete;
  RawEngine &operator=(const RawEngine &) = delete;
  RawEngine(RawEngine &&) = delete;
  RawEngine &operator=(RawEngine &&) = delete;

  [[nodiscard]] BayanEngine *get() const { return engine_; }

  // Runs on the engine thread, inside the callback, for every message, after the message is kept.
  std::function<void(BayanEngine *, const QJsonObject &)> onMessage;

  // Posts a request and returns its identifier, or 0 if the engine refused it; remembers its type, so that its reply can be checked.
  qint64 request(const QString &type, const QJsonObject &payload = {}) {
    const qint64 id = nextId_++;
    if (!postBytes(compact(QJsonObject{{u"v"_s, 1}, {u"id"_s, id}, {u"type"_s, type}, {u"payload"_s, payload}}))) {
      return 0;
    }
    const std::scoped_lock lock(mutex_);
    requestTypes_[id] = type;
    return id;
  }
  // Posts a request whose identifier the caller chose, as given.
  qint64 rawRequest(const QJsonObject &envelope) {
    const qint64 id = envelope.value(u"id"_s).toInteger(0);
    return postBytes(compact(envelope)) ? id : 0;
  }
  bool post(const QString &type, const QJsonObject &payload = {}) {
    return postBytes(compact(QJsonObject{{u"v"_s, 1}, {u"type"_s, type}, {u"payload"_s, payload}}));
  }
  bool postBytes(const QByteArray &json) {
    return bayan_engine_post(engine_, bytesOf(json), static_cast<std::size_t>(json.size())) == BAYAN_STATUS_OK;
  }
  // Takes the next identifier, for a request posted with rawRequest().
  qint64 takeId() { return nextId_++; }

  // Waits until a message satisfies the predicate; returns it, or an empty object after 10 seconds.
  QJsonObject waitFor(const std::function<bool(const QJsonObject &)> &predicate) {
    std::unique_lock lock(mutex_);
    QJsonObject found;
    arrived_.wait_for(lock, 10s, [&] {
      for (const QJsonObject &message : std::as_const(received_)) {
        if (predicate(message)) {
          found = message;
          return true;
        }
      }
      return false;
    });
    return found;
  }
  QJsonObject waitForReply(qint64 id) {
    return waitFor([id](const QJsonObject &message) { return message.value(u"re"_s).toInteger(0) == id; });
  }

  [[nodiscard]] QList<QJsonObject> received() const {
    const std::scoped_lock lock(mutex_);
    return received_;
  }
  [[nodiscard]] QString requestType(qint64 id) const {
    const std::scoped_lock lock(mutex_);
    const auto found = requestTypes_.find(id);
    return found == requestTypes_.end() ? QString() : found->second;
  }
  // Called by a test's onMessage when it frees the engine inside the callback, so that the destructor does not free it again.
  void markFreedInCallback() { freedInCallback_ = true; }
  // Frees the engine from the test's thread: bayan_engine_free waits for the engine thread, and the callback is never called again after it
  // returns (bayan_ffi.h), so the messages received are then all there will be.
  void free() {
    bayan_engine_free(engine_);
    engine_ = nullptr;
  }

private:
  static void callback(void *userData, const std::uint8_t *json, std::size_t length) {
    auto *self = static_cast<RawEngine *>(userData);
    const QJsonObject message =
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the C interface passes UTF-8 as bytes.
        QJsonDocument::fromJson(QByteArray(reinterpret_cast<const char *>(json), static_cast<qsizetype>(length))).object();
    {
      const std::scoped_lock lock(self->mutex_);
      self->received_.append(message);
    }
    if (self->onMessage) {
      self->onMessage(self->engine_, message);
    }
    self->arrived_.notify_all();
  }

  BayanEngine *engine_ = nullptr;
  std::atomic<bool> freedInCallback_{false};
  qint64 nextId_ = 1;
  mutable std::mutex mutex_;
  std::condition_variable arrived_;
  QList<QJsonObject> received_;
  std::map<qint64, QString> requestTypes_;
};

// Waits for the reply to a request and returns whether it succeeded.
bool succeeds(RawEngine &engine, qint64 id) { return id > 0 && engine.waitForReply(id).value(u"ok"_s).toBool(false); }

// Opened by one thread and waited for by another, for at most 10 seconds, as long as RawEngine::waitFor waits for a message.
class Gate {
public:
  void open() {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    opened_.notify_all();
  }
  // Returns whether the gate was opened within 10 seconds.
  bool wait() {
    std::unique_lock lock(mutex_);
    return opened_.wait_for(lock, 10s, [this] { return open_; });
  }

private:
  std::mutex mutex_;
  std::condition_variable opened_;
  bool open_ = false;
};

} // namespace

class TestCInterface final : public QObject {
  Q_OBJECT

private slots:
  void theHeaderHasTheStatusesOfTheRealEngine();
  void renderTileReturnsWrongThreadInsideAnyCallback();
  void tilesAreRenderedAfterThePostedMessages();
  void tilesCarryTheRenderRevision();
  void freeingInsideTheCallbackDeliversNothingMore();
  void theEngineStopsAfterItsLastRestart();
  void theEngineHasStoppedWhenItsLastErrorArrives();
  void everyMessageOfTheEngineMatchesTheSchema();
};

void TestCInterface::theHeaderHasTheStatusesOfTheRealEngine() {
  // The values of the generated header that the shell relies on; the header itself is compared with the SDK's by engine.sdk_copies.
  static_assert(BAYAN_STATUS_OK == 0 && BAYAN_STATUS_INVALID_ARGUMENT == 1 && BAYAN_STATUS_NOT_FOUND == 2 &&
                BAYAN_STATUS_BUFFER_TOO_SMALL == 3 && BAYAN_STATUS_INTERNAL_ERROR == 4 && BAYAN_STATUS_WRONG_THREAD == 5);
  QVERIFY(bayan_version() != nullptr);
}

void TestCInterface::renderTileReturnsWrongThreadInsideAnyCallback() {
  // Inside its own callback, waiting for the engine thread would wait for itself; inside another engine's callback it could wait for an
  // engine that waits for this one. Both get BAYAN_STATUS_WRONG_THREAD at once (engine protocol §8), while posting from the callback works.
  RawEngine other;
  QVERIFY(other.get() != nullptr);
  RawEngine engine;
  QVERIFY(engine.get() != nullptr);
  std::atomic<int> ownStatus{-1};
  std::atomic<int> otherStatus{-1};
  std::atomic<int> postStatus{-1};
  engine.onMessage = [&](BayanEngine *self, const QJsonObject &message) {
    if (message.value(u"re"_s).toInteger(0) == 1) {
      ownStatus = renderTile(self);
      otherStatus = renderTile(other.get());
      const QByteArray json = compact(QJsonObject{{u"v"_s, 1}, {u"type"_s, u"no.such.message"_s}});
      postStatus = bayan_engine_post(self, bytesOf(json), static_cast<std::size_t>(json.size()));
    }
  };
  QVERIFY(succeeds(engine, engine.request(u"hello"_s, helloPayload())));
  // The message posted from inside the callback is handled after the current one: it has no identifier, so the engine reports its error as
  // engine.error. The statuses are read only once that has arrived: RawEngine keeps each message before it runs onMessage, so the reply to
  // hello can arrive while the callback is still making its calls, but the engine.error only after the callback has returned.
  const QJsonObject error = engine.waitFor([](const QJsonObject &message) { return message.value(u"type"_s) == u"engine.error"_s; });
  QCOMPARE(ownStatus.load(), BAYAN_STATUS_WRONG_THREAD);
  QCOMPARE(otherStatus.load(), BAYAN_STATUS_WRONG_THREAD);
  QCOMPARE(postStatus.load(), BAYAN_STATUS_OK);
  QVERIFY(!error.isEmpty());
  // Outside any callback the same call renders the tile.
  QVERIFY(succeeds(engine,
                   engine.request(u"doc.open"_s, QJsonObject{{u"blob"_s, static_cast<qint64>(bayan_blob_put(engine.get(), nullptr, 0))}})));
  QCOMPARE(renderTile(engine.get()), BAYAN_STATUS_OK);
}

void TestCInterface::tilesAreRenderedAfterThePostedMessages() {
  // bayan_render_tile waits for the messages posted before it (engine protocol §3.1, §8): a tile requested right after doc.open is posted,
  // without waiting for its reply, shows the document, and one requested right after doc.close is posted finds no document.
  RawEngine engine;
  QVERIFY(engine.get() != nullptr);
  const BayanBlobId blob = bayan_blob_put(engine.get(), nullptr, 0);
  QVERIFY(blob != 0);
  const qint64 hello = engine.request(u"hello"_s, helloPayload());
  const qint64 open = engine.request(u"doc.open"_s, QJsonObject{{u"blob"_s, static_cast<qint64>(blob)}});
  QVERIFY(hello > 0 && open > 0);
  QCOMPARE(renderTile(engine.get()), BAYAN_STATUS_OK);
  // The tile above assumed that the document is number 1.
  QCOMPARE(engine.waitForReply(open).value(u"payload"_s).toObject().value(u"doc_id"_s).toInteger(), 1);
  QVERIFY(engine.request(u"doc.close"_s, QJsonObject{{u"doc_id"_s, 1}}) > 0);
  QCOMPARE(renderTile(engine.get()), BAYAN_STATUS_NOT_FOUND);
  QCOMPARE(bayan_blob_release(engine.get(), blob), BAYAN_STATUS_OK);
}

void TestCInterface::tilesCarryTheRenderRevision() {
  // Every tile reports the render revision it shows (engine protocol §14.6): a document opens at revision 1 in print mode; a view.set that
  // only changes the viewport changes nothing that tiles show, and one that changes the mode raises the revision and invalidates. The NULL
  // that the header allows for revision_out is accepted.
  RawEngine engine;
  QVERIFY(engine.get() != nullptr);
  QVERIFY(succeeds(engine, engine.request(u"hello"_s, helloPayload())));
  const auto blob = static_cast<qint64>(bayan_blob_put(engine.get(), nullptr, 0));
  const QJsonObject opened = engine.waitForReply(engine.request(u"doc.open"_s, QJsonObject{{u"blob"_s, blob}}));
  QCOMPARE(opened.value(u"payload"_s).toObject().value(u"revision"_s).toInteger(), 1);
  std::uint64_t revision = 0;
  QCOMPARE(renderTile(engine.get(), &revision), BAYAN_STATUS_OK);
  QCOMPARE(revision, std::uint64_t{1});
  QVERIFY(succeeds(engine, engine.request(u"view.set"_s, viewIn(u"print"_s))));
  QCOMPARE(renderTile(engine.get(), &revision), BAYAN_STATUS_OK);
  QCOMPARE(revision, std::uint64_t{1});
  const qint64 draft = engine.request(u"view.set"_s, viewIn(u"draft"_s));
  QCOMPARE(renderTile(engine.get(), &revision), BAYAN_STATUS_OK);
  QCOMPARE(revision, std::uint64_t{2});
  QVERIFY(succeeds(engine, draft));
  const QJsonObject invalidation =
      engine.waitFor([](const QJsonObject &message) { return message.value(u"type"_s) == u"render.invalidate"_s; });
  QCOMPARE(invalidation.value(u"payload"_s).toObject().value(u"revision"_s).toInteger(), 2);
  // Only the mode's change invalidated anything.
  int invalidations = 0;
  for (const QJsonObject &message : engine.received()) {
    invalidations += message.value(u"type"_s) == u"render.invalidate"_s ? 1 : 0;
  }
  QCOMPARE(invalidations, 1);
  QCOMPARE(renderTile(engine.get(), nullptr), BAYAN_STATUS_OK);
  QCOMPARE(bayan_blob_release(engine.get(), static_cast<BayanBlobId>(blob)), BAYAN_STATUS_OK);
}

void TestCInterface::theEngineStopsAfterItsLastRestart() {
  // The binding counts the restarts (engine protocol §14.2): the first three failures within ten minutes ask for restarts 1 to 3 of 3, and
  // the fourth carries restart null. Then the engine has stopped: posting and rendering return BAYAN_STATUS_INTERNAL_ERROR, and the
  // callback is not called again. The stub takes the values from its test switch, so that the rule is written only in the engine.
  RawEngine engine(allowPanic());
  QVERIFY(engine.get() != nullptr);
  QList<QJsonValue> restarts;
  for (int failure = 1; failure <= 4; ++failure) {
    QVERIFY(succeeds(engine, engine.request(u"hello"_s, helloPayload())));
    QVERIFY(engine.request(u"diag.panic"_s) > 0);
    const QJsonObject error = engine.waitFor([&restarts](const QJsonObject &message) {
      return message.value(u"type"_s) == u"engine.error"_s &&
             message.value(u"payload"_s).toObject().value(u"recoverable"_s) == QJsonValue(false) &&
             std::cmp_greater(message.value(u"seq"_s).toInteger(), restarts.size());
    });
    QVERIFY2(!error.isEmpty(), qPrintable(u"failure %1"_s.arg(failure)));
    restarts.append(error.value(u"payload"_s).toObject().value(u"restart"_s));
    if (restarts.last().isNull()) {
      break;
    }
  }
  const auto restart = [](int number) { return QJsonValue(QJsonObject{{u"number"_s, number}, {u"limit"_s, 3}}); };
  QCOMPARE(restarts, (QList<QJsonValue>{restart(1), restart(2), restart(3), QJsonValue(QJsonValue::Null)}));
  const QByteArray hello =
      compact(QJsonObject{{u"v"_s, 1}, {u"id"_s, engine.takeId()}, {u"type"_s, u"hello"_s}, {u"payload"_s, helloPayload()}});
  QCOMPARE(bayan_engine_post(engine.get(), bytesOf(hello), static_cast<std::size_t>(hello.size())), BAYAN_STATUS_INTERNAL_ERROR);
  QCOMPARE(renderTile(engine.get()), BAYAN_STATUS_INTERNAL_ERROR);
  const qsizetype received = engine.received().size();
  QTest::qWait(200);
  QCOMPARE(engine.received().size(), received);
}

void TestCInterface::theEngineHasStoppedWhenItsLastErrorArrives() {
  // The engine stops before it delivers the messages of the failure that uses up its restarts, the error panic in reply to the message that
  // failed and the engine.error that says restart: null, as bayan-core's engine thread does (engine protocol §14.2). So posting fails with
  // BAYAN_STATUS_INTERNAL_ERROR (bayan_ffi.h) inside the callback that receives either of them, and on another thread as soon as the
  // engine.error has arrived. Here the callback waits until the test's thread has posted, so that the two threads take their turns in a
  // fixed order and the outcome does not depend on which of them runs first. Rendering fails too, and the callback is not called again:
  // once bayan_engine_free has returned, which waits for the engine thread, nothing has followed that engine.error.
  Gate arrived;
  Gate posted;
  std::atomic<qint64> lastFailure{0};
  std::atomic<int> inReply{-1};
  std::atomic<int> inError{-1};
  std::atomic<qsizetype> receivedByError{0};
  RawEngine engine(allowPanic());
  QVERIFY(engine.get() != nullptr);
  // Opened however the test ends, so that the callback never waits for a test that has stopped.
  const auto release = qScopeGuard([&posted] { posted.open(); });
  // Every post is a hello with an identifier of its own, the message with which a shell starts a new session after a failure.
  const auto hello = [&engine] {
    return compact(QJsonObject{{u"v"_s, 1}, {u"id"_s, engine.takeId()}, {u"type"_s, u"hello"_s}, {u"payload"_s, helloPayload()}});
  };
  const QByteArray helloInReply = hello();
  const QByteArray helloInError = hello();
  const QByteArray helloOutside = hello();
  const auto postTo = [](BayanEngine *target, const QByteArray &json) {
    return bayan_engine_post(target, bytesOf(json), static_cast<std::size_t>(json.size()));
  };
  // The callback keeps copies of the hellos and postTo, which are destroyed before the engine, whose destructor waits for its thread: on a
  // run that fails early, a late message must find nothing destroyed. All else it uses is declared before the engine, or is the engine.
  engine.onMessage = [&engine, &lastFailure, &inReply, &inError, &receivedByError, &arrived, &posted, postTo, helloInReply,
                      helloInError](BayanEngine *self, const QJsonObject &message) {
    const qint64 re = message.value(u"re"_s).toInteger(0);
    if (re != 0 && re == lastFailure) {
      inReply = postTo(self, helloInReply);
    } else if (message.value(u"type"_s) == u"engine.error"_s && message.value(u"payload"_s).toObject().value(u"restart"_s).isNull() &&
               receivedByError == 0) {
      inError = postTo(self, helloInError);
      receivedByError = engine.received().size();
      arrived.open();
      posted.wait();
    }
  };
  // Three failures within ten minutes use up the restarts, and the fourth stops the engine, which handles the messages in order.
  for (int failure = 1; failure <= 3; ++failure) {
    QVERIFY(engine.request(u"hello"_s, helloPayload()) > 0);
    QVERIFY(engine.request(u"diag.panic"_s) > 0);
  }
  QVERIFY(engine.request(u"hello"_s, helloPayload()) > 0);
  lastFailure = engine.takeId();
  QCOMPARE(engine.rawRequest(QJsonObject{{u"v"_s, 1}, {u"id"_s, lastFailure.load()}, {u"type"_s, u"diag.panic"_s}}), lastFailure.load());
  QVERIFY(arrived.wait());
  // The engine.error has arrived, and the callback that received it is still running: the test's thread posts now.
  const int outside = postTo(engine.get(), helloOutside);
  posted.open();
  QCOMPARE(std::tuple(inReply.load(), inError.load(), outside),
           std::tuple(BAYAN_STATUS_INTERNAL_ERROR, BAYAN_STATUS_INTERNAL_ERROR, BAYAN_STATUS_INTERNAL_ERROR));
  QCOMPARE(renderTile(engine.get()), BAYAN_STATUS_INTERNAL_ERROR);
  engine.free();
  const QList<QJsonObject> received = engine.received();
  QCOMPARE(received.size(), receivedByError.load());
  QCOMPARE(received.last().value(u"payload"_s).toObject().value(u"restart"_s), QJsonValue(QJsonValue::Null));
}

void TestCInterface::freeingInsideTheCallbackDeliversNothingMore() {
  // view.set is answered with an empty reply followed by events (engine protocol §6.2): view.pages, view.layout.progress and
  // overlay.update. Freeing the engine inside the callback that receives the reply returns at once, and the events are never delivered: the
  // callback is never called again (bayan_ffi.h).
  auto engine = std::make_unique<RawEngine>();
  QVERIFY(engine->get() != nullptr);
  QVERIFY(succeeds(*engine, engine->request(u"hello"_s, helloPayload())));
  const auto blob = static_cast<qint64>(bayan_blob_put(engine->get(), nullptr, 0));
  QVERIFY(succeeds(*engine, engine->request(u"doc.open"_s, QJsonObject{{u"blob"_s, blob}})));
  std::atomic<bool> freed{false};
  std::atomic<bool> calledAfterFree{false};
  RawEngine *raw = engine.get();
  engine->onMessage = [&freed, &calledAfterFree, raw](BayanEngine *self, const QJsonObject &message) {
    if (freed) {
      calledAfterFree = true;
      return;
    }
    if (message.value(u"re"_s).toInteger(0) == kViewRequest) {
      raw->markFreedInCallback();
      bayan_engine_free(self);
      freed = true;
    }
  };
  const QJsonObject viewport{{u"x"_s, 0}, {u"y"_s, 0}, {u"width"_s, 800}, {u"height"_s, 600}};
  QCOMPARE(engine->request(u"view.set"_s, QJsonObject{{u"doc_id"_s, 1},
                                                      {u"viewport"_s, viewport},
                                                      {u"zoom"_s, 1.0},
                                                      {u"device_scale"_s, 1.0},
                                                      {u"mode"_s, u"print"_s},
                                                      {u"show_formatting_marks"_s, false}}),
           kViewRequest);
  QTRY_VERIFY(freed);
  QTest::qWait(300);
  QVERIFY(!calledAfterFree);
  QCOMPARE(engine->received().last().value(u"re"_s).toInteger(), kViewRequest);
}

void TestCInterface::everyMessageOfTheEngineMatchesTheSchema() {
  // A conversation that makes the engine send every kind of message it has: replies, events and errors. Every one of them must be a message
  // the protocol's schema allows, and the conversation must have produced the kinds expected of this engine.
  RawEngine engine;
  QVERIFY(engine.get() != nullptr);
  const auto waitedFor = [&engine](qint64 id) { return id > 0 && !engine.waitForReply(id).isEmpty(); };

  // Errors before the handshake: a hello without a common version, a message for another protocol version, a request before hello, and
  // bytes that are not JSON, which have no identifier to reply to.
  QVERIFY(waitedFor(engine.request(u"hello"_s, QJsonObject{{u"protocol_versions"_s, QJsonArray{99}}})));
  QVERIFY(waitedFor(engine.rawRequest(QJsonObject{{u"v"_s, 0}, {u"id"_s, engine.takeId()}, {u"type"_s, u"doc.close"_s}})));
  QVERIFY(waitedFor(engine.request(u"doc.open"_s, QJsonObject{{u"blob"_s, 1}})));
  QVERIFY(engine.postBytes("not json"_ba));

  // The handshake and the document.
  QVERIFY(waitedFor(engine.request(
      u"hello"_s,
      QJsonObject{
          {u"protocol_versions"_s, QJsonArray{1}},
          {u"shell"_s,
           QJsonObject{{u"name"_s, u"tst_cinterface"_s}, {u"version"_s, u"0"_s}, {u"platform"_s, u"linux"_s}, {u"runtime"_s, u"native"_s}}},
          {u"capabilities"_s,
           QJsonObject{{u"clipboard_formats"_s, QJsonArray{u"text/plain"_s}}, {u"ime"_s, true}, {u"accessibility"_s, true}}},
          {u"locale"_s, u"en"_s},
          {u"theme"_s, u"light"_s}})));
  const auto blob = static_cast<qint64>(bayan_blob_put(engine.get(), nullptr, 0));
  QVERIFY(waitedFor(engine.request(u"doc.open"_s, QJsonObject{{u"blob"_s, blob}})));
  QCOMPARE(bayan_blob_release(engine.get(), static_cast<BayanBlobId>(blob)), BAYAN_STATUS_OK);
  const QJsonObject viewport{{u"x"_s, 0}, {u"y"_s, 0}, {u"width"_s, 1024}, {u"height"_s, 768}};
  QVERIFY(waitedFor(engine.request(u"view.set"_s, QJsonObject{{u"doc_id"_s, 1},
                                                              {u"viewport"_s, viewport},
                                                              {u"zoom"_s, 1.0},
                                                              {u"device_scale"_s, 1.0},
                                                              {u"mode"_s, u"print"_s},
                                                              {u"show_formatting_marks"_s, false}})));
  // A new mode changes what the tiles show, so the engine invalidates the pages (engine protocol §14.6 item 2); print mode comes back
  // after.
  QVERIFY(waitedFor(engine.request(u"view.set"_s, viewIn(u"draft"_s))));
  QVERIFY(waitedFor(engine.request(u"view.set"_s, viewIn(u"print"_s))));
  QVERIFY(waitedFor(engine.request(u"query.a11y"_s, QJsonObject{{u"doc_id"_s, 1}})));

  // Input, which the mock document of the real engine answers with changes to its editable line; the stub answers unsupported_message.
  const QJsonObject noModifiers{{u"shift"_s, false}, {u"ctrl"_s, false}, {u"alt"_s, false}, {u"meta"_s, false}};
  QVERIFY(waitedFor(engine.request(u"input.text"_s, QJsonObject{{u"doc_id"_s, 1}, {u"text"_s, u"abc"_s}})));
  QVERIFY(waitedFor(engine.request(u"input.key"_s, QJsonObject{{u"doc_id"_s, 1},
                                                               {u"key"_s, u"ArrowLeft"_s},
                                                               {u"code"_s, u"ArrowLeft"_s},
                                                               {u"modifiers"_s, noModifiers},
                                                               {u"repeat"_s, false},
                                                               {u"composing"_s, false}})));
  for (const QString &phase : {u"start"_s, u"update"_s, u"end"_s}) {
    QVERIFY(waitedFor(engine.request(
        u"input.composition"_s, QJsonObject{{u"doc_id"_s, 1},
                                            {u"phase"_s, phase},
                                            {u"text"_s, phase == u"update"_s ? u"か"_s : QString()},
                                            {u"selection"_s, QJsonObject{{u"start"_s, 0}, {u"end"_s, phase == u"update"_s ? 1 : 0}}}})));
  }
  QVERIFY(waitedFor(engine.request(u"input.pointer"_s, QJsonObject{{u"doc_id"_s, 1},
                                                                   {u"kind"_s, u"down"_s},
                                                                   {u"x"_s, 150},
                                                                   {u"y"_s, 140},
                                                                   {u"button"_s, 0},
                                                                   {u"clicks"_s, 1},
                                                                   {u"modifiers"_s, noModifiers},
                                                                   {u"pointer_type"_s, u"mouse"_s}})));
  QVERIFY(waitedFor(engine.request(u"ui.manifest"_s, QJsonObject{{u"locale"_s, u"en"_s}})));

  // Replacing, selecting, hit-testing, pasting and copying (engine protocol §14.4, §14.5), in the mock document's editable line, node 5;
  // the stub answers input.paste and clipboard.copy and refuses the rest with unsupported_message. The blobs that a copy's reply holds
  // belong to the test, which releases them.
  const auto position = [](int offset) { return QJsonObject{{u"node"_s, 5}, {u"offset"_s, offset}}; };
  QVERIFY(waitedFor(engine.request(
      u"input.text"_s,
      QJsonObject{{u"doc_id"_s, 1}, {u"text"_s, u"xy"_s}, {u"replace"_s, QJsonObject{{u"node"_s, 5}, {u"start"_s, 0}, {u"end"_s, 0}}}})));
  QVERIFY(
      waitedFor(engine.request(u"input.select"_s, QJsonObject{{u"doc_id"_s, 1}, {u"anchor"_s, position(0)}, {u"focus"_s, position(1)}})));
  QVERIFY(waitedFor(engine.request(u"query.hit"_s, QJsonObject{{u"doc_id"_s, 1}, {u"x"_s, 150}, {u"y"_s, 140}})));
  const QByteArray pastedText = "pasted"_ba;
  const auto pasted = static_cast<qint64>(bayan_blob_put(engine.get(), bytesOf(pastedText), static_cast<std::size_t>(pastedText.size())));
  QVERIFY(waitedFor(engine.request(
      u"input.paste"_s,
      QJsonObject{{u"doc_id"_s, 1}, {u"items"_s, QJsonArray{QJsonObject{{u"mime"_s, u"text/plain"_s}, {u"blob"_s, pasted}}}}})));
  QCOMPARE(bayan_blob_release(engine.get(), static_cast<BayanBlobId>(pasted)), BAYAN_STATUS_OK);
  QVERIFY(
      waitedFor(engine.request(u"input.select"_s, QJsonObject{{u"doc_id"_s, 1}, {u"anchor"_s, position(0)}, {u"focus"_s, position(2)}})));
  const QJsonObject copied = engine.waitForReply(engine.request(u"clipboard.copy"_s, QJsonObject{{u"doc_id"_s, 1}, {u"cut"_s, true}}));
  QVERIFY(!copied.isEmpty());
  for (const auto &item : copied.value(u"payload"_s).toObject().value(u"items"_s).toArray()) {
    QCOMPARE(bayan_blob_release(engine.get(), static_cast<BayanBlobId>(item.toObject().value(u"blob"_s).toInteger(0))), BAYAN_STATUS_OK);
  }

  // A tile through the message, a recording and its replay; the blobs the engine creates belong to the test, which releases them.
  QJsonObject tile = tileRequest();
  tile.insert(u"width"_s, 8);
  tile.insert(u"height"_s, 8);
  const QJsonObject tileReply = engine.waitForReply(engine.request(u"render.tile"_s, tile));
  QVERIFY(!tileReply.isEmpty());
  const QJsonObject recordStart = engine.waitForReply(engine.request(u"diag.record.start"_s));
  QVERIFY(!recordStart.isEmpty());
  QVERIFY(waitedFor(engine.request(u"input.text"_s, QJsonObject{{u"doc_id"_s, 1}, {u"text"_s, u"d"_s}})));
  const QJsonObject recording = engine.waitForReply(engine.request(u"diag.record.stop"_s));
  QVERIFY(!recording.isEmpty());
  const qint64 recordingBlob = recording.value(u"payload"_s).toObject().value(u"blob"_s).toInteger(0);
  QVERIFY(waitedFor(engine.request(u"diag.replay"_s, QJsonObject{{u"blob"_s, recordingBlob}})));
  for (const qint64 created : {tileReply.value(u"payload"_s).toObject().value(u"blob"_s).toInteger(0), recordingBlob}) {
    if (created != 0) {
      QCOMPARE(bayan_blob_release(engine.get(), static_cast<BayanBlobId>(created)), BAYAN_STATUS_OK);
    }
  }

  // Errors in the session: a document that is not open, an unknown message with and without an identifier, diag.panic without its switch.
  QVERIFY(waitedFor(engine.request(u"doc.close"_s, QJsonObject{{u"doc_id"_s, 1}})));
  QVERIFY(waitedFor(engine.request(u"doc.close"_s, QJsonObject{{u"doc_id"_s, 1}})));
  QVERIFY(waitedFor(engine.request(u"no.such.message"_s)));
  QVERIFY(engine.post(u"no.such.message"_s));
  QVERIFY(waitedFor(engine.request(u"diag.panic"_s)));

  // A panic, from an engine created with the test switch that allows it.
  RawEngine panicking(allowPanic());
  QVERIFY(panicking.get() != nullptr);
  QVERIFY(waitedFor(panicking.request(u"hello"_s, helloPayload())));
  QVERIFY(waitedFor(panicking.request(u"diag.panic"_s)));
  QVERIFY(!panicking
               .waitFor([](const QJsonObject &message) {
                 return message.value(u"type"_s) == u"engine.error"_s &&
                        message.value(u"payload"_s).toObject().value(u"recoverable"_s) == QJsonValue(false);
               })
               .isEmpty());

  // The stub's own test switches (src/engine/stub/bayan_engine_stub.cpp) send only messages the real engine could send too: a refused
  // doc.open, a welcome with another engine version, and the restart values of the switch, here one beyond what the real engine gives,
  // which the shell must refuse but the schema allows. The real engine refuses to start with switches it does not know.
  std::vector<std::unique_ptr<RawEngine>> switched;
  if (isStub()) {
    switched.push_back(std::make_unique<RawEngine>(QJsonObject{
        {
            u"test"_s,
            QJsonObject{
                {u"doc_open"_s, u"fail"_s},
                {u"engine_version"_s, u"<b>9.9.9</b>"_s},
                {u"allow_panic"_s, true},
                {u"restarts"_s, QJsonArray{QJsonObject{{u"number"_s, 7}, {u"limit"_s, 3}}}},
                {u"clipboard_formats"_s, QJsonArray{u"text/plain"_s, u"text/html"_s}},
                {u"clipboard_copy"_s, QJsonArray{QJsonObject{{u"mime"_s, u"text/html"_s}, {u"text"_s, u"<p>x</p>"_s}}}},
            },
        },
    }));
    RawEngine &stub = *switched.back();
    QVERIFY(stub.get() != nullptr);
    QVERIFY(waitedFor(stub.request(u"hello"_s, helloPayload())));
    // A reply to clipboard.copy that holds items, from an engine of the switch whose test page opens; the test releases the blob.
    switched.push_back(std::make_unique<RawEngine>(QJsonObject{
        {u"test"_s, QJsonObject{{u"clipboard_copy"_s, QJsonArray{QJsonObject{{u"mime"_s, u"text/plain"_s}, {u"text"_s, u"copied"_s}}}}}},
    }));
    RawEngine &copying = *switched.back();
    QVERIFY(copying.get() != nullptr);
    QVERIFY(!copying.waitForReply(copying.request(u"hello"_s, helloPayload())).isEmpty());
    const auto copyingBlob = static_cast<qint64>(bayan_blob_put(copying.get(), nullptr, 0));
    QVERIFY(!copying.waitForReply(copying.request(u"doc.open"_s, QJsonObject{{u"blob"_s, copyingBlob}})).isEmpty());
    QCOMPARE(bayan_blob_release(copying.get(), static_cast<BayanBlobId>(copyingBlob)), BAYAN_STATUS_OK);
    const QJsonObject items = copying.waitForReply(copying.request(u"clipboard.copy"_s, QJsonObject{{u"doc_id"_s, 1}}));
    const QJsonArray copiedItems = items.value(u"payload"_s).toObject().value(u"items"_s).toArray();
    QVERIFY2(copiedItems.size() == 1, QJsonDocument(items).toJson(QJsonDocument::Compact).constData());
    QCOMPARE(bayan_blob_release(copying.get(), static_cast<BayanBlobId>(copiedItems.at(0).toObject().value(u"blob"_s).toInteger(0))),
             BAYAN_STATUS_OK);
    const auto stubBlob = static_cast<qint64>(bayan_blob_put(stub.get(), nullptr, 0));
    QVERIFY(!stub.waitForReply(stub.request(u"doc.open"_s, QJsonObject{{u"blob"_s, stubBlob}})).isEmpty());
    QVERIFY(waitedFor(stub.request(u"diag.panic"_s)));
    QVERIFY(!stub.waitFor([](const QJsonObject &message) { return message.value(u"type"_s) == u"engine.error"_s; }).isEmpty());
    // Switches the stub does not know, and values of the wrong type, make it refuse to start.
    for (const QJsonObject &test : {
             QJsonObject{{u"restarts"_s, QJsonArray{1}}},
             QJsonObject{{u"restarts"_s, QJsonArray{QJsonObject{}}}},
             QJsonObject{{u"hello"_s, u"sometimes"_s}},
             QJsonObject{{u"query_a11y"_s, true}},
             QJsonObject{{u"clipboard_formats"_s, QJsonArray{1}}},
             QJsonObject{{u"clipboard_formats"_s, u"text/plain"_s}},
             QJsonObject{{u"clipboard_copy"_s, u"sometimes"_s}},
             QJsonObject{{u"clipboard_copy"_s, QJsonArray{QJsonObject{{u"mime"_s, u"text/plain"_s}}}}},
         }) {
      QVERIFY(RawEngine(QJsonObject{{u"test"_s, test}}).get() == nullptr);
    }
  } else {
    QVERIFY(RawEngine(QJsonObject{{u"test"_s, QJsonObject{{u"doc_open"_s, u"fail"_s}}}}).get() == nullptr);
  }

  // Every message checks out, and the kinds of messages are those this engine sends.
  QSet<QString> kinds;
  std::vector<RawEngine *> sources{&engine, &panicking};
  for (const auto &stub : switched) {
    sources.push_back(stub.get());
  }
  for (RawEngine *source : sources) {
    for (const QJsonObject &message : source->received()) {
      const QString requestType = source->requestType(message.value(u"re"_s).toInteger(0));
      const QStringList problems = bayan::test::ProtocolSchema::engineProtocol().problemsOfMessageFromEngine(message, requestType);
      QVERIFY2(problems.isEmpty(),
               qPrintable(QString::fromUtf8(QJsonDocument(message).toJson(QJsonDocument::Compact)) + u"\n"_s + problems.join(u'\n')));
      if (message.contains(u"re"_s)) {
        kinds.insert(message.value(u"ok"_s).toBool() ? requestType
                                                     : u"error "_s + message.value(u"error"_s).toObject().value(u"code"_s).toString());
      } else {
        const QJsonObject payload = message.value(u"payload"_s).toObject();
        kinds.insert(message.value(u"type"_s).toString() +
                     (payload.contains(u"code"_s) ? u" "_s + payload.value(u"code"_s).toString() : QString()));
      }
    }
  }
  QSet<QString> expected{
      u"hello"_s,
      u"ui.manifest"_s,
      u"doc.open"_s,
      u"view.set"_s,
      u"doc.close"_s,
      u"view.pages"_s,
      u"render.invalidate"_s,
      u"view.layout.progress"_s,
      u"overlay.update"_s,
      u"input.paste"_s,
      u"clipboard.copy"_s,
      u"error unsupported_protocol_version"_s,
      u"error handshake_required"_s,
      u"error not_found"_s,
      u"error unsupported_message"_s,
      u"error not_allowed"_s,
      u"error panic"_s,
      u"engine.error invalid_message"_s,
      u"engine.error unsupported_message"_s,
      u"engine.error panic"_s,
  };
  if (isStub()) {
    QVERIFY2(!mockDocumentRequired(), "the engine has no mock document");
    expected.insert(u"error limit_exceeded"_s);
  } else {
    // The real engine implements what the stub refuses: the mock document's accessibility tree and input, tiles through messages,
    // recordings and replays.
    expected.unite(QSet<QString>{
        u"query.a11y"_s,
        u"a11y.update"_s,
        u"input.text"_s,
        u"input.key"_s,
        u"input.composition"_s,
        u"input.pointer"_s,
        u"input.select"_s,
        u"query.hit"_s,
        u"render.tile"_s,
        u"diag.record.start"_s,
        u"diag.record.stop"_s,
        u"diag.replay"_s,
    });
  }
  const QSet<QString> missing = expected - kinds;
  QVERIFY2(missing.isEmpty(), qPrintable(u"no message of these kinds: "_s + QStringList(missing.cbegin(), missing.cend()).join(u", "_s)));
}

QTEST_GUILESS_MAIN(TestCInterface)
#include "tst_cinterface.moc"
