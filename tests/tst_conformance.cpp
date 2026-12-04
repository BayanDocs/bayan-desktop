// The conformance vectors of engine protocol §15: shared test cases with their expected results, which bayan-core's tests check against the
// engine, its bindings and reference shells, and both shells against their own code. They are read from the copies in
// src/engine/stub/schema/conformance, compiled into this test, which engine.sdk_copies compares with the C SDK's whenever the app is built
// against one. Every case marked shell or desktop runs here:
// - restart.json: the messages a shell sends and receives around engine failures, through SessionTracker, with which DocumentSession
//   sorts every message from the engine into handle, ignore, restart and stop (§12.1, §14.2); tst_documentsession tests what the
//   session then does;
// - tile-grid.json: the page sizes and tile rectangles of TileGrid (§14.6 item 3);
// - a11y-limits.json: which accessibility trees the shell accepts, and which parts of a node's children it asks for (§14.7 item 1);
// - keys.json: which presses KeyBindings sends to the engine, with the key data that the engine resolves for each platform and runtime,
//   which the file's engine cases hold (§14.3); and the shell must be able to read the key data of every platform and runtime;
// - text-input.json: the message that the shell sends for a platform's edit of the text it mirrors (§14.4), built by the shell's own code:
//   AccessibleText for the text and editable-text interfaces, ImeTranslator for an input method's range relative to the caret. The text
//   and the selection that the engine shows afterwards need an engine: app.canvas runs the same cases through Qt's interfaces against the
//   real engine and checks them.
// A case of these files that the test does not recognize, by its for, its fields or its inputs, fails it, so that a new case cannot pass
// unnoticed (§15); cases for the engine, the bindings and the web shell are recognized and left to them.

#include "accessibletext.h"
#include "engine.h"
#include "imetranslator.h"
#include "keybindings.h"
#include "protocol.h"
#include "sessiontracker.h"
#include "tilegrid.h"

#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtGui/QInputMethodEvent>
#include <QtTest/QTest>

#include <optional>

using namespace Qt::StringLiterals;
using namespace bayan;

namespace {

// A vector file, after the checks of its format that §15 gives: { format, format_version, protocol_version, area, cases, removed }.
QJsonObject vectorFile(const QString &area) {
  QFile file(u":/bayan/test/conformance/"_s + area + u".json"_s);
  if (!file.open(QIODevice::ReadOnly)) {
    qWarning("The conformance vectors of %s are missing", qPrintable(area));
    return {};
  }
  return QJsonDocument::fromJson(file.readAll()).object();
}

QSet<QString> keysOf(const QJsonObject &object) {
  const QStringList keys = object.keys();
  return {keys.cbegin(), keys.cend()};
}

QSet<QString> forOf(const QJsonObject &testCase) {
  QSet<QString> who;
  for (const auto &value : testCase.value(u"for"_s).toArray()) {
    who.insert(value.toString());
  }
  return who;
}

// Whether a case is this shell's: marked shell or desktop.
bool isOurs(const QJsonObject &testCase) {
  const QSet<QString> who = forOf(testCase);
  return who.contains(u"shell"_s) || who.contains(u"desktop"_s);
}

// The kinds of case a file may hold: who they are for, and their fields. A case that matches none of them is one the test does not know.
struct CaseKind {
  QSet<QString> fields;
  QSet<QString> forValues;
};

// Checks the format of a file and that it holds only cases of the given kinds; returns the cases, or nothing after logging what is wrong.
std::optional<QJsonArray> recognizedCases(const QString &area, const QList<CaseKind> &kinds) {
  const QJsonObject file = vectorFile(area);
  if (file.isEmpty()) {
    return std::nullopt;
  }
  if (file.value(u"format"_s) != u"bayan-engine-conformance"_s || file.value(u"format_version"_s) != QJsonValue(1) ||
      file.value(u"protocol_version"_s) != QJsonValue(Engine::kProtocolVersion) || file.value(u"area"_s) != area ||
      !file.value(u"cases"_s).isArray() || !file.value(u"removed"_s).isArray() ||
      keysOf(file) != QSet<QString>{u"format"_s, u"format_version"_s, u"protocol_version"_s, u"area"_s, u"cases"_s, u"removed"_s}) {
    qWarning("%s.json does not have the format of engine protocol §15 for protocol version %d", qPrintable(area), Engine::kProtocolVersion);
    return std::nullopt;
  }
  static const QRegularExpression idPattern(u"^[a-z0-9]+(-[a-z0-9]+)*$"_s);
  QSet<QString> ids;
  for (const auto &removed : file.value(u"removed"_s).toArray()) {
    ids.insert(removed.toString());
  }
  for (const auto &value : file.value(u"cases"_s).toArray()) {
    const QJsonObject testCase = value.toObject();
    const QString id = testCase.value(u"id"_s).toString();
    const bool known = std::ranges::any_of(kinds, [&testCase](const CaseKind &kind) {
      const QSet<QString> who = forOf(testCase);
      return keysOf(testCase) == kind.fields && !who.isEmpty() && who.size() == testCase.value(u"for"_s).toArray().size() &&
             (who - kind.forValues).isEmpty();
    });
    if (!known || !idPattern.match(id).hasMatch() || ids.contains(id) || !testCase.value(u"description"_s).isString()) {
      qWarning("%s.json: the case %s is not one this test recognizes", qPrintable(area), qPrintable(id));
      return std::nullopt;
    }
    ids.insert(id);
  }
  return file.value(u"cases"_s).toArray();
}

// Whether a tile-grid case gives its page and its expectation with exactly the fields that tileGridCases checks, so that a field that a
// later version of the vectors adds cannot go unchecked (§15).
bool hasKnownTileGridFields(const QJsonObject &testCase) {
  const QSet<QString> size{u"width"_s, u"height"_s};
  const QSet<QString> rect{u"x"_s, u"y"_s, u"width"_s, u"height"_s};
  const QJsonObject expected = testCase.value(u"expect"_s).toObject();
  if (keysOf(testCase.value(u"page"_s).toObject()) != size ||
      keysOf(expected) != QSet<QString>{u"pixels"_s, u"columns"_s, u"rows"_s, u"tiles"_s} ||
      keysOf(expected.value(u"pixels"_s).toObject()) != size || !expected.value(u"tiles"_s).isArray()) {
    return false;
  }
  const QJsonArray tiles = expected.value(u"tiles"_s).toArray();
  return std::ranges::all_of(tiles, [&rect](const QJsonValue &tile) {
    const QJsonObject object = tile.toObject();
    return keysOf(object) == QSet<QString>{u"column"_s, u"row"_s, u"pixels"_s, u"blu"_s} &&
           keysOf(object.value(u"pixels"_s).toObject()) == rect && keysOf(object.value(u"blu"_s).toObject()) == rect;
  });
}

// Whether a key case's expectation holds exactly send, which keyCases checks, and runs, the engine's.
bool hasKnownKeyExpectation(const QJsonObject &testCase) {
  return keysOf(testCase.value(u"expect"_s).toObject()) == QSet<QString>{u"send"_s, u"runs"_s};
}

// The case with the field "extra" added to the object at path: field names, and indices into arrays.
QJsonObject withExtraField(const QJsonObject &testCase, const QStringList &path) {
  QList<QJsonValue> chain{testCase};
  for (const QString &step : path) {
    const QJsonValue current = chain.last();
    chain.append(current.isArray() ? current.toArray().at(step.toInt()) : current.toObject().value(step));
  }
  QJsonObject leaf = chain.last().toObject();
  leaf.insert(u"extra"_s, true);
  QJsonValue value = leaf;
  for (qsizetype depth = path.size() - 1; depth >= 0; --depth) {
    const QJsonValue &container = chain.at(depth);
    if (container.isArray()) {
      QJsonArray array = container.toArray();
      array.replace(path.at(depth).toInt(), value);
      value = array;
    } else {
      QJsonObject object = container.toObject();
      object.insert(path.at(depth), value);
      value = object;
    }
  }
  return value.toObject();
}

QString compact(const QJsonValue &value) {
  return QString::fromUtf8(value.isObject() ? QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact)
                                            : QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact));
}

// restart.json: what a step expects, as SessionTracker's decision; nothing for an expectation the test does not know.
std::optional<SessionTracker::Decision> expectedDecision(const QJsonValue &expect) {
  using Action = SessionTracker::Action;
  if (expect == u"handle"_s) {
    return SessionTracker::Decision{.action = Action::Handle};
  }
  if (expect == u"ignore"_s) {
    return SessionTracker::Decision{.action = Action::Ignore};
  }
  if (expect == u"stop"_s) {
    return SessionTracker::Decision{.action = Action::Stop};
  }
  const QJsonObject restart = expect.toObject().value(u"restart"_s).toObject();
  if (keysOf(expect.toObject()) == QSet<QString>{u"restart"_s} && keysOf(restart) == QSet<QString>{u"number"_s, u"limit"_s}) {
    return SessionTracker::Decision{
        .action = Action::Restart,
        .restart =
            {
                .number = static_cast<quint32>(restart.value(u"number"_s).toInteger()),
                .limit = static_cast<quint32>(restart.value(u"limit"_s).toInteger()),
            },
    };
  }
  return std::nullopt;
}

// a11y-limits.json: the tree that a case's generator describes (the generator's description in conformance.schema.json).
QJsonObject paragraph(qint64 id, const QString &text) { return QJsonObject{{u"id"_s, id}, {u"role"_s, u"paragraph"_s}, {u"text"_s, text}}; }

std::optional<QJsonObject> generatedTree(const QJsonObject &tree) {
  QJsonObject document{{u"id"_s, 1}, {u"role"_s, u"document"_s}};
  const QString generator = tree.value(u"generator"_s).toString();
  if (generator == u"chain"_s && keysOf(tree) == QSet<QString>{u"generator"_s, u"depth"_s}) {
    const qint64 depth = tree.value(u"depth"_s).toInteger();
    std::optional<QJsonObject> below;
    for (qint64 level = depth; level >= 2; --level) {
      QJsonObject node = paragraph(level, QString::number(level));
      if (below) {
        node.insert(u"children"_s, QJsonArray{*below});
      }
      below = node;
    }
    if (below) {
      document.insert(u"children"_s, QJsonArray{*below});
    }
    return document;
  }
  const QSet<QString> wideFields{u"generator"_s, u"children"_s, u"child_count"_s, u"children_start"_s, u"text_units"_s};
  if (generator == u"wide"_s && tree.contains(u"children"_s) && (keysOf(tree) - wideFields).isEmpty()) {
    const qint64 held = tree.value(u"children"_s).toInteger();
    const qint64 start = tree.value(u"children_start"_s).toInteger(0);
    const qint64 units = tree.value(u"text_units"_s).toInteger(0);
    QJsonArray children;
    for (qint64 index = start; index < start + held; ++index) {
      children.append(paragraph(index + 2, units > 0 ? QString(static_cast<qsizetype>(units), u'x') : QString::number(index)));
    }
    if (tree.contains(u"child_count"_s)) {
      document.insert(u"child_count"_s, tree.value(u"child_count"_s));
      if (held > 0) {
        document.insert(u"children_start"_s, start);
      }
    }
    if (held > 0 || !tree.contains(u"child_count"_s)) {
      document.insert(u"children"_s, children);
    }
    return document;
  }
  return std::nullopt;
}

// keys.json: a press as input.key would carry it.
std::optional<protocol::KeyInput> pressOf(const QJsonObject &press) {
  const QSet<QString> fields{u"key"_s, u"code"_s, u"ctrl"_s, u"shift"_s, u"alt"_s, u"meta"_s, u"composing"_s};
  if (keysOf(press) != fields) {
    return std::nullopt;
  }
  return protocol::KeyInput{
      .key = press.value(u"key"_s).toString(),
      .code = press.value(u"code"_s).toString(),
      .modifiers =
          {
              .shift = press.value(u"shift"_s).toBool(),
              .ctrl = press.value(u"ctrl"_s).toBool(),
              .alt = press.value(u"alt"_s).toBool(),
              .meta = press.value(u"meta"_s).toBool(),
          },
      .repeat = false,
      .composing = press.value(u"composing"_s).toBool(),
  };
}

// The key data of a manifest case, as the reply to ui.manifest carries them.
std::optional<protocol::UiManifest> manifestOf(const QJsonObject &manifestCase) {
  const QJsonObject expected = manifestCase.value(u"expect"_s).toObject();
  if (keysOf(expected) != QSet<QString>{u"commands"_s, u"keys"_s}) {
    return std::nullopt;
  }
  return protocol::parseUiManifest(QJsonObject{
      {u"manifest_version"_s, 0},
      {u"locale"_s, u"en-US"_s},
      {u"commands"_s, expected.value(u"commands"_s)},
      {u"keys"_s, expected.value(u"keys"_s)},
      {u"ribbon"_s, QJsonObject{{u"tabs"_s, QJsonArray{}}}},
  });
}

} // namespace

class TestConformance final : public QObject {
  Q_OBJECT

private slots:
  void restartCases();
  void tileGridCases();
  void accessibilityLimitCases();
  void keyCases();
  void textInputCases();
  void unknownCasesAreNotRecognized();
  void unknownExpectationsAreNotRecognized();
};

void TestConformance::restartCases() {
  const auto cases = recognizedCases(
      u"restart"_s,
      {
          {.fields = {u"id"_s, u"description"_s, u"for"_s, u"steps"_s}, .forValues = {u"shell"_s, u"desktop"_s, u"web"_s}},
          {.fields = {u"id"_s, u"description"_s, u"for"_s, u"failures_ms"_s, u"expect"_s}, .forValues = {u"binding"_s}},
          {
              .fields = {u"id"_s, u"description"_s, u"for"_s, u"runtime"_s, u"config"_s, u"messages"_s, u"replays"_s, u"expect"_s},
              .forValues = {u"binding"_s},
          },
      });
  if (!cases) {
    QFAIL("the vectors could not be read");
  }
  int run = 0;
  for (const auto &value : *cases) {
    const QJsonObject testCase = value.toObject();
    if (!isOurs(testCase)) {
      continue;
    }
    const QString id = testCase.value(u"id"_s).toString();
    SessionTracker tracker;
    for (const auto &stepValue : testCase.value(u"steps"_s).toArray()) {
      const QJsonObject step = stepValue.toObject();
      if (keysOf(step) == QSet<QString>{u"shell_sends"_s}) {
        const QJsonObject message = step.value(u"shell_sends"_s).toObject();
        tracker.sent(message.value(u"type"_s).toString(), message.value(u"id"_s).toInteger(0));
        continue;
      }
      // The desktop has no worker host, so a case of this shell with one of its control messages is one the test does not know.
      QVERIFY2(keysOf(step) == (QSet<QString>{u"engine_sends"_s, u"expect"_s}), qPrintable(id + u": a step of an unknown kind"_s));
      const QJsonObject message = step.value(u"engine_sends"_s).toObject();
      const auto expected = expectedDecision(step.value(u"expect"_s));
      if (!expected) {
        QFAIL(qPrintable(id + u": an unknown expectation "_s + compact(step.value(u"expect"_s))));
      }
      const QJsonObject payload = message.value(u"payload"_s).toObject();
      const SessionTracker::Decision decision = message.contains(u"re"_s)
                                                    ? tracker.reply(message.value(u"re"_s).toInteger(), message.value(u"ok"_s).toBool(),
                                                                    payload, message.value(u"error"_s).toObject())
                                                    : tracker.event(message.value(u"type"_s).toString(), payload);
      QVERIFY2(decision == *expected, qPrintable(id + u": "_s + compact(message)));
    }
    ++run;
  }
  QVERIFY(run >= 6);
}

void TestConformance::tileGridCases() {
  const auto cases = recognizedCases(u"tile-grid"_s, {
                                                         {
                                                             .fields =
                                                                 {
                                                                     u"id"_s,
                                                                     u"description"_s,
                                                                     u"for"_s,
                                                                     u"page"_s,
                                                                     u"zoom"_s,
                                                                     u"device_scale"_s,
                                                                     u"tile_size"_s,
                                                                     u"expect"_s,
                                                                 },
                                                             .forValues = {u"shell"_s},
                                                         },
                                                     });
  if (!cases) {
    QFAIL("the vectors could not be read");
  }
  int run = 0;
  for (const auto &value : *cases) {
    const QJsonObject testCase = value.toObject();
    const QString id = testCase.value(u"id"_s).toString();
    QVERIFY2(hasKnownTileGridFields(testCase), qPrintable(id + u": fields this test does not check"_s));
    const QJsonObject size = testCase.value(u"page"_s).toObject();
    const protocol::Page page{
        .index = 0,
        .width = size.value(u"width"_s).toInteger(),
        .height = size.value(u"height"_s).toInteger(),
        .section = 0,
        .x = 0,
        .y = 0,
    };
    // s = zoom × device_scale, in double precision (§14.6 item 3).
    const double scale = testCase.value(u"zoom"_s).toDouble() * testCase.value(u"device_scale"_s).toDouble();
    const int tileSize = testCase.value(u"tile_size"_s).toInt();
    const TileGrid grid(scale, tileSize);
    QVERIFY2(grid.tileSize() == tileSize, qPrintable(id + u": a tile size the canvas does not use"_s));
    const QJsonObject expected = testCase.value(u"expect"_s).toObject();
    const QJsonObject pixels = expected.value(u"pixels"_s).toObject();
    QVERIFY2(grid.pageWidthPixels(page) == pixels.value(u"width"_s).toInteger(), qPrintable(id));
    QVERIFY2(grid.pageHeightPixels(page) == pixels.value(u"height"_s).toInteger(), qPrintable(id));
    QVERIFY2(grid.columns(page) == expected.value(u"columns"_s).toInt(), qPrintable(id));
    QVERIFY2(grid.rows(page) == expected.value(u"rows"_s).toInt(), qPrintable(id));
    for (const auto &tileValue : expected.value(u"tiles"_s).toArray()) {
      const QJsonObject tile = tileValue.toObject();
      const int column = tile.value(u"column"_s).toInt();
      const int row = tile.value(u"row"_s).toInt();
      const DeviceRect devicePixels = grid.tilePixels(page, column, row);
      const QJsonObject wantedPixels = tile.value(u"pixels"_s).toObject();
      QVERIFY2((devicePixels == DeviceRect{.x = wantedPixels.value(u"x"_s).toInteger(),
                                           .y = wantedPixels.value(u"y"_s).toInteger(),
                                           .width = wantedPixels.value(u"width"_s).toInteger(),
                                           .height = wantedPixels.value(u"height"_s).toInteger()}),
               qPrintable(id + u": the pixels of tile "_s + QString::number(column) + u","_s + QString::number(row)));
      QVERIFY2(protocol::toJson(grid.tileRect(page, column, row)) == tile.value(u"blu"_s).toObject(),
               qPrintable(id + u": the rectangle of tile "_s + QString::number(column) + u","_s + QString::number(row)));
    }
    ++run;
  }
  QVERIFY(run >= 10);
}

void TestConformance::accessibilityLimitCases() {
  const auto cases = recognizedCases(
      u"a11y-limits"_s,
      {
          {.fields = {u"id"_s, u"description"_s, u"for"_s, u"root_level"_s, u"tree"_s, u"expect"_s}, .forValues = {u"shell"_s}},
          {.fields = {u"id"_s, u"description"_s, u"for"_s, u"tree"_s, u"expect"_s}, .forValues = {u"engine"_s}},
          {.fields = {u"id"_s, u"description"_s, u"for"_s, u"tree"_s, u"caret"_s, u"expect"_s}, .forValues = {u"engine"_s}},
          {.fields = {u"id"_s, u"description"_s, u"for"_s, u"tree"_s, u"query"_s, u"expect"_s}, .forValues = {u"engine"_s}},
      });
  if (!cases) {
    QFAIL("the vectors could not be read");
  }
  int run = 0;
  for (const auto &value : *cases) {
    const QJsonObject testCase = value.toObject();
    if (!isOurs(testCase)) {
      continue;
    }
    const QString id = testCase.value(u"id"_s).toString();
    const auto tree = generatedTree(testCase.value(u"tree"_s).toObject());
    if (!tree) {
      QFAIL(qPrintable(id + u": a tree of an unknown generator"_s));
    }
    const QJsonObject expected = testCase.value(u"expect"_s).toObject();
    QVERIFY2(keysOf(expected) == (QSet<QString>{u"accept"_s, u"queries"_s}), qPrintable(id + u": an unknown expectation"_s));
    // A tree beyond the limits, or one that contradicts itself, breaks the protocol: the shell does not accept it (§14.1 item 5).
    const auto parsed = protocol::parseAccessibleTree(*tree, 1, testCase.value(u"root_level"_s).toInt());
    QVERIFY2(parsed.has_value() == expected.value(u"accept"_s).toBool(), qPrintable(id));
    QJsonArray queries;
    if (parsed) {
      for (const protocol::MissingChildren &missing : parsed->missingChildren()) {
        queries.append(QJsonObject{
            {u"node"_s, static_cast<qint64>(missing.node)},
            {u"children"_s, QJsonObject{{u"start"_s, qint64{missing.start}}, {u"count"_s, qint64{missing.count}}}},
        });
      }
    }
    QVERIFY2(queries == expected.value(u"queries"_s).toArray(), qPrintable(id + u": "_s + compact(queries)));
    ++run;
  }
  QVERIFY(run >= 10);
}

void TestConformance::keyCases() {
  const auto cases = recognizedCases(
      u"keys"_s,
      {
          {.fields = {u"id"_s, u"description"_s, u"for"_s, u"platform"_s, u"runtime"_s, u"expect"_s}, .forValues = {u"engine"_s}},
          {
              .fields = {u"id"_s, u"description"_s, u"for"_s, u"manifest"_s, u"layout"_s, u"press"_s, u"expect"_s},
              .forValues = {u"engine"_s, u"shell"_s},
          },
      });
  if (!cases) {
    QFAIL("the vectors could not be read");
  }
  // The key data of every platform and runtime, as the engine resolves them: the shell must be able to read each of them.
  QMap<QString, KeyBindings> manifests;
  for (const auto &value : *cases) {
    const QJsonObject testCase = value.toObject();
    if (testCase.contains(u"platform"_s)) {
      const auto manifest = manifestOf(testCase);
      if (!manifest) {
        QFAIL(qPrintable(testCase.value(u"id"_s).toString() + u": key data the shell cannot read"_s));
      }
      manifests.insert(testCase.value(u"id"_s).toString(), KeyBindings(*manifest));
    }
  }
  QCOMPARE(manifests.size(), 14);
  int run = 0;
  for (const auto &value : *cases) {
    const QJsonObject testCase = value.toObject();
    if (!isOurs(testCase)) {
      continue;
    }
    const QString id = testCase.value(u"id"_s).toString();
    const auto press = pressOf(testCase.value(u"press"_s).toObject());
    if (!press) {
      QFAIL(qPrintable(id + u": a press with unknown fields"_s));
    }
    const QString manifest = testCase.value(u"manifest"_s).toString();
    QVERIFY2(manifests.contains(manifest), qPrintable(id + u": no manifest case "_s + manifest));
    const QJsonObject expected = testCase.value(u"expect"_s).toObject();
    QVERIFY2(hasKnownKeyExpectation(testCase) && expected.value(u"send"_s).isBool(), qPrintable(id + u": an unknown expectation"_s));
    QVERIFY2(manifests.value(manifest).sends(*press) == expected.value(u"send"_s).toBool(), qPrintable(id));
    ++run;
  }
  QVERIFY(run >= 30);
}

void TestConformance::textInputCases() {
  const auto cases = recognizedCases(
      u"text-input"_s,
      {
          {
              .fields = {u"id"_s, u"description"_s, u"for"_s, u"before"_s, u"platform"_s, u"send"_s, u"expect"_s},
              .forValues = {u"shell"_s, u"engine"_s},
          },
          {.fields = {u"id"_s, u"description"_s, u"for"_s, u"before"_s, u"steps"_s, u"expect"_s}, .forValues = {u"engine"_s}},
      });
  if (!cases) {
    QFAIL("the vectors could not be read");
  }
  int run = 0;
  for (const auto &value : *cases) {
    const QJsonObject testCase = value.toObject();
    if (!isOurs(testCase)) {
      continue;
    }
    const QString id = testCase.value(u"id"_s).toString();
    // The text the shell mirrors: a document whose one paragraph is the case's editable node, as the engine shows it. A composition, or
    // any other input this runner does not know, fails the case (§15).
    const QJsonObject before = testCase.value(u"before"_s).toObject();
    QVERIFY2((keysOf(before) - QSet<QString>{u"node"_s, u"text"_s, u"anchor"_s, u"focus"_s}).isEmpty(),
             qPrintable(id + u": an unknown input"_s));
    const qint64 node = before.value(u"node"_s).toInteger();
    const QString text = before.value(u"text"_s).toString();
    const int focus = before.value(u"focus"_s).toInt(static_cast<int>(text.size()));
    const QJsonObject paragraph{{u"id"_s, node}, {u"role"_s, u"paragraph"_s}, {u"text"_s, text}, {u"editable"_s, true}};
    const auto tree = protocol::parseAccessibleTree(
        QJsonObject{
            {u"id"_s, node == 1 ? 2 : 1},
            {u"role"_s, u"document"_s},
            {u"children"_s, QJsonArray{paragraph}},
        },
        1);
    if (!tree) {
      QFAIL(qPrintable(id + u": the mirror's tree was refused"_s));
    }
    const AccessibleText mirror(*tree);
    const int start = mirror.segmentOf(static_cast<quint64>(node))->start;
    // The platform's edit, through the shell's code for it.
    const QJsonObject platform = testCase.value(u"platform"_s).toObject();
    const QString newText = platform.value(u"text"_s).toString();
    const auto edit = [&mirror, &newText](int from, int to) {
      const auto range = mirror.editableRange(from, to);
      return range ? QJsonObject{{u"type"_s, u"input.text"_s}, {u"payload"_s, protocol::textPayload(newText, range)}} : QJsonObject();
    };
    const auto select = [&mirror](int anchor, int to) {
      const auto from = mirror.positionAt(anchor);
      const auto end = mirror.positionAt(to);
      return from && end ? QJsonObject{{u"type"_s, u"input.select"_s}, {u"payload"_s, protocol::selectPayload(*from, *end)}}
                         : QJsonObject();
    };
    const QStringList kinds = (keysOf(platform) - QSet<QString>{u"text"_s}).values();
    QVERIFY2(kinds.size() == 1, qPrintable(id + u": an unknown platform edit"_s));
    const QString &kind = kinds.first();
    const QJsonValue parameters = platform.value(kind);
    const auto parameter = [&parameters](const QString &name) { return parameters.toObject().value(name).toInt(); };
    QJsonObject message;
    if (kind == u"replace"_s || kind == u"delete"_s) {
      message = edit(start + parameter(u"start"_s), start + parameter(u"end"_s));
    } else if (kind == u"replace_from_caret"_s) {
      // Qt's input-method event, as ImeTranslator and the canvas turn it into a range of the node.
      QInputMethodEvent event;
      event.setCommitString(newText, parameter(u"from"_s), parameter(u"length"_s));
      ImeTranslator ime;
      const std::vector<ImeAction> actions = ime.translate(event);
      QVERIFY2(actions.size() == 1 && actions.front().kind == ImeAction::Kind::Replace, qPrintable(id));
      const auto fromCaret = ImeTranslator::rangeFromCaret(text, focus, actions.front().replaceFrom, actions.front().length);
      QVERIFY2(fromCaret.has_value(), qPrintable(id + u": the range lies outside the text"_s));
      const auto [from, to] = fromCaret.value_or(std::pair(0, 0));
      const protocol::TextReplace range{.node = static_cast<quint64>(node), .start = from, .end = to};
      message = QJsonObject{{u"type"_s, u"input.text"_s}, {u"payload"_s, protocol::textPayload(actions.front().text, range)}};
    } else if (kind == u"insert"_s) {
      message = edit(start + parameters.toInt(), start + parameters.toInt());
    } else if (kind == u"select"_s) {
      message = select(start + parameter(u"anchor"_s), start + parameter(u"focus"_s));
    } else if (kind == u"caret"_s) {
      message = select(start + parameters.toInt(), start + parameters.toInt());
    } else {
      QFAIL(qPrintable(id + u": an unknown platform edit "_s + kind));
    }
    QVERIFY2(message == testCase.value(u"send"_s).toObject(), qPrintable(id + u": "_s + compact(message)));
    // What the engine shows afterwards: app.canvas checks it against the real engine.
    const QJsonObject expected = testCase.value(u"expect"_s).toObject();
    QVERIFY2(keysOf(expected) == (QSet<QString>{u"text"_s, u"anchor"_s, u"focus"_s}), qPrintable(id + u": an unknown expectation"_s));
    ++run;
  }
  QVERIFY(run >= 7);
}

void TestConformance::unknownCasesAreNotRecognized() {
  // The recognizer itself: a case marked for a party it does not know, or with a field it does not know, fails, as does a file of another
  // format version.
  const QList<CaseKind> kinds{{.fields = {u"id"_s, u"description"_s, u"for"_s, u"steps"_s}, .forValues = {u"shell"_s}}};
  QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u"the case .* is not one this test recognizes"_s));
  QVERIFY(!recognizedCases(u"restart"_s, kinds));
  QTest::ignoreMessage(QtWarningMsg, QRegularExpression(u"missing"_s));
  QVERIFY(!recognizedCases(u"no-such-area"_s, kinds));
}

void TestConformance::unknownExpectationsAreNotRecognized() {
  // A field that the runners do not check, anywhere in a tile-grid case's page or expectation or in a key case's expectation, fails the
  // case: the vectors' own cases pass, and each of them with one field more does not.
  const QJsonArray tileGrid = vectorFile(u"tile-grid"_s).value(u"cases"_s).toArray();
  const QJsonArray keys = vectorFile(u"keys"_s).value(u"cases"_s).toArray();
  QVERIFY(!tileGrid.isEmpty() && !keys.isEmpty());
  const QJsonObject tileCase = tileGrid.first().toObject();
  QVERIFY(hasKnownTileGridFields(tileCase));
  for (const QStringList &path : {
           QStringList{u"expect"_s},
           QStringList{u"page"_s},
           QStringList{u"expect"_s, u"pixels"_s},
           QStringList{u"expect"_s, u"tiles"_s, u"0"_s},
           QStringList{u"expect"_s, u"tiles"_s, u"0"_s, u"pixels"_s},
           QStringList{u"expect"_s, u"tiles"_s, u"0"_s, u"blu"_s},
       }) {
    QVERIFY2(!hasKnownTileGridFields(withExtraField(tileCase, path)), qPrintable(path.join(u'/')));
  }
  QJsonObject keyCase;
  for (const auto &value : keys) {
    if (value.toObject().contains(u"press"_s)) {
      keyCase = value.toObject();
      break;
    }
  }
  QVERIFY(hasKnownKeyExpectation(keyCase));
  QVERIFY(!hasKnownKeyExpectation(withExtraField(keyCase, {u"expect"_s})));
}

QTEST_GUILESS_MAIN(TestConformance)
#include "tst_conformance.moc"
