#include "canvasaccessible.h"

#include "accessibletext.h"
#include "documentcanvas.h"
#include "documentsession.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QLocale>
#include <QtGui/QWindow>
#include <QtQuick/QQuickWindow>

#include <algorithm>
#include <utility>

using namespace Qt::StringLiterals;

namespace bayan {
namespace {

// A rectangle in an item's coordinates, in screen coordinates as accessibility reports them.
QRect screenRect(const QQuickItem &item, const QRectF &itemRect) {
  const QQuickWindow *window = item.window();
  if (window == nullptr) {
    return {};
  }
  QRectF rect = item.mapRectToScene(itemRect).translated(window->mapToGlobal(QPointF(0, 0)));
  // A caret position has no width; give it one pixel so that every bridge reports a usable rectangle.
  rect.setWidth(std::max<qreal>(rect.width(), 1.0));
  return rect.toAlignedRect();
}

} // namespace

QAccessibleInterface *canvasAccessibleFactory(const QString &className, QObject *object) {
  if (className == QLatin1StringView(DocumentCanvas::staticMetaObject.className())) {
    if (auto *canvas = qobject_cast<DocumentCanvas *>(object)) {
      return new CanvasAccessible(canvas); // NOLINT(cppcoreguidelines-owning-memory): Qt's accessibility cache takes ownership.
    }
  }
  return nullptr;
}

void installCanvasAccessibleFactory() { QAccessible::installFactory(&canvasAccessibleFactory); }

CanvasAccessible::CanvasAccessible(DocumentCanvas *canvas) : QAccessibleObject(canvas) {
  // From now on a screen reader (or a test) is looking: the canvas starts reporting text and caret changes.
  canvas->setAccessibleInterfaceActive(true);
}

DocumentCanvas *CanvasAccessible::canvas() const { return qobject_cast<DocumentCanvas *>(object()); }

bool CanvasAccessible::isValid() const { return canvas() != nullptr; }

QWindow *CanvasAccessible::window() const {
  const DocumentCanvas *canvas = this->canvas();
  return canvas == nullptr ? nullptr : canvas->window();
}

QAccessibleInterface *CanvasAccessible::parent() const {
  const DocumentCanvas *canvas = this->canvas();
  QQuickWindow *window = canvas == nullptr ? nullptr : canvas->window();
  if (window == nullptr) {
    return nullptr;
  }
  // The nearest ancestor that is in the accessibility tree, as Qt Quick's own items report it (QAccessibleQuickItem::parent).
  for (QQuickItem *ancestor = canvas->parentItem(); ancestor != nullptr; ancestor = ancestor->parentItem()) {
    if (ancestor == window->contentItem()) {
      break;
    }
    if (QAccessibleInterface *interface = QAccessible::queryAccessibleInterface(ancestor)) {
      return interface;
    }
  }
  if (QAccessibleInterface *root = window->accessibleRoot()) {
    return root;
  }
  return QAccessible::queryAccessibleInterface(window);
}

QAccessibleInterface *CanvasAccessible::child(int /*index*/) const { return nullptr; }

int CanvasAccessible::childCount() const { return 0; }

int CanvasAccessible::indexOfChild(const QAccessibleInterface * /*child*/) const { return -1; }

QAccessibleInterface *CanvasAccessible::childAt(int /*x*/, int /*y*/) const { return nullptr; }

QString CanvasAccessible::text(QAccessible::Text type) const {
  const DocumentCanvas *canvas = this->canvas();
  if (canvas == nullptr) {
    return {};
  }
  switch (type) {
  case QAccessible::Name:
    // The document's own name from the engine; the shell's label until the engine has sent its tree.
    return canvas->accessibleText().name().isEmpty() ? QCoreApplication::translate("DocumentCanvas", "Document")
                                                     : canvas->accessibleText().name();
  case QAccessible::Value:
    return canvas->accessibleText().text();
  default:
    return {};
  }
}

void CanvasAccessible::setText(QAccessible::Text /*type*/, const QString & /*text*/) {
  // Replacing the whole document's text at once is not something a screen reader should do: edits go through the editable-text interface,
  // as ranges of an editable node (engine protocol §14.4).
}

QRect CanvasAccessible::rect() const {
  const DocumentCanvas *canvas = this->canvas();
  return canvas == nullptr ? QRect() : screenRect(*canvas, canvas->boundingRect());
}

QAccessible::Role CanvasAccessible::role() const {
  // An editable multi-line text: macOS shows it as a text area (AXTextArea), Windows as an edit control with UI Automation's text pattern,
  // and AT-SPI as an editable text. "Document" would be the semantically closer role, but macOS gives document roles no text value.
  return QAccessible::EditableText;
}

QAccessible::State CanvasAccessible::state() const {
  QAccessible::State state;
  const DocumentCanvas *canvas = this->canvas();
  if (canvas == nullptr) {
    state.invalid = true;
    return state;
  }
  state.focusable = true;
  state.focused = canvas->hasActiveFocus();
  state.editable = true;
  state.multiLine = true;
  // The engine reports its selection in the tree and takes input.select (engine protocol §14.4, §14.7 item 2).
  state.selectableText = true;
  state.invisible = !canvas->isVisible() || canvas->window() == nullptr || !canvas->window()->isVisible();
  return state;
}

void *CanvasAccessible::interface_cast(QAccessible::InterfaceType type) {
  switch (type) {
  case QAccessible::TextInterface:
    return static_cast<QAccessibleTextInterface *>(&text_);
  case QAccessible::EditableTextInterface:
    return static_cast<QAccessibleEditableTextInterface *>(&editableText_);
  case QAccessible::ActionInterface:
    return static_cast<QAccessibleActionInterface *>(&action_);
  case QAccessible::AttributesInterface:
    return static_cast<QAccessibleAttributesInterface *>(&attributes_);
  default:
    return nullptr;
  }
}

QString CanvasAccessible::attributeText(const QString &lang, std::optional<protocol::TextDirection> dir) {
  // The language is a BCP 47 tag, checked when the tree arrived (protocol::isLanguageTag), so that it can hold neither ":" nor ";".
  QString result;
  if (!lang.isEmpty()) {
    result += u"language:"_s + lang + u';';
  }
  if (dir) {
    result += *dir == protocol::TextDirection::Rtl ? u"writing-mode:rl;"_s : u"writing-mode:lr;"_s;
  }
  return result;
}

int CanvasAccessible::cursorPosition() const {
  const DocumentCanvas *canvas = this->canvas();
  return canvas == nullptr ? 0 : canvas->accessibleCursorPosition();
}

void CanvasAccessible::select(int anchor, int focus) const {
  // The engine decides where a caret or a selection may be: in v1 only in its editable line, and CORE-125 decides selections in text that
  // is not editable. The interface reports the engine's selection once it answers (§14.4).
  const DocumentCanvas *canvas = this->canvas();
  const auto from = canvas != nullptr ? canvas->accessibleText().positionAt(anchor) : std::nullopt;
  const auto to = canvas != nullptr ? canvas->accessibleText().positionAt(focus) : std::nullopt;
  if (from && to && canvas->session() != nullptr) {
    canvas->session()->sendSelection(*from, *to);
  }
}

void CanvasAccessible::replace(int start, int end, const QString &text) const {
  // One input.text with the range it replaces, in the node's own offsets: an insertion is a range whose ends are equal, a deletion empty
  // text (§14.4). Only an editable node's text can be edited, and an edit that changes nothing is not sent.
  const DocumentCanvas *canvas = this->canvas();
  const auto range = canvas != nullptr ? canvas->accessibleText().editableRange(start, end) : std::nullopt;
  if (range && (range->start != range->end || !text.isEmpty()) && canvas->session() != nullptr) {
    canvas->session()->sendText(text, range);
  }
}

QString CanvasAccessible::lineText(const std::optional<AccessibleText::Range> &line, int *startOffset, int *endOffset) const {
  const DocumentCanvas *canvas = this->canvas();
  if (canvas == nullptr || !line) {
    *startOffset = -1;
    *endOffset = -1;
    return {};
  }
  *startOffset = line->start;
  *endOffset = line->end;
  return canvas->accessibleText().text().mid(line->start, line->end - line->start);
}

void CanvasAccessible::Text::selection(int selectionIndex, int *startOffset, int *endOffset) const {
  const DocumentCanvas *canvas = owner_.canvas();
  if (canvas == nullptr || selectionIndex < 0 || std::cmp_greater_equal(selectionIndex, canvas->accessibleSelections().size())) {
    *startOffset = 0;
    *endOffset = 0;
    return;
  }
  // Qt's interface has no direction for a selection: it gets the range from its smaller end to its larger one.
  const auto [start, end] = canvas->accessibleSelections().at(static_cast<std::size_t>(selectionIndex)).ordered();
  *startOffset = start;
  *endOffset = end;
}

int CanvasAccessible::Text::selectionCount() const {
  const DocumentCanvas *canvas = owner_.canvas();
  return canvas == nullptr ? 0 : static_cast<int>(canvas->accessibleSelections().size());
}

void CanvasAccessible::Text::addSelection(int startOffset, int endOffset) {
  // The engine holds one selection in v1: a new one replaces it.
  owner_.select(startOffset, endOffset);
}

void CanvasAccessible::Text::removeSelection(int selectionIndex) {
  // What is left is a caret at the selection's focus.
  const DocumentCanvas *canvas = owner_.canvas();
  if (canvas != nullptr && selectionIndex >= 0 && std::cmp_less(selectionIndex, canvas->accessibleSelections().size())) {
    const int focus = canvas->accessibleSelections().at(static_cast<std::size_t>(selectionIndex)).focus;
    owner_.select(focus, focus);
  }
}

void CanvasAccessible::Text::setSelection(int /*selectionIndex*/, int startOffset, int endOffset) {
  // Qt gives no direction: the start is the anchor and the end the focus.
  owner_.select(startOffset, endOffset);
}

int CanvasAccessible::Text::cursorPosition() const { return owner_.cursorPosition(); }

void CanvasAccessible::Text::setCursorPosition(int position) { owner_.select(position, position); }

QString CanvasAccessible::Text::textBeforeOffset(int offset, QAccessible::TextBoundaryType boundaryType, int *startOffset,
                                                 int *endOffset) const {
  const DocumentCanvas *canvas = owner_.canvas();
  if (boundaryType != QAccessible::LineBoundary || canvas == nullptr) {
    return QAccessibleTextInterface::textBeforeOffset(offset, boundaryType, startOffset, endOffset);
  }
  return owner_.lineText(canvas->accessibleText().lineBefore(offset), startOffset, endOffset);
}

QString CanvasAccessible::Text::textAfterOffset(int offset, QAccessible::TextBoundaryType boundaryType, int *startOffset,
                                                int *endOffset) const {
  const DocumentCanvas *canvas = owner_.canvas();
  if (boundaryType != QAccessible::LineBoundary || canvas == nullptr) {
    return QAccessibleTextInterface::textAfterOffset(offset, boundaryType, startOffset, endOffset);
  }
  return owner_.lineText(canvas->accessibleText().lineAfter(offset), startOffset, endOffset);
}

QString CanvasAccessible::Text::textAtOffset(int offset, QAccessible::TextBoundaryType boundaryType, int *startOffset,
                                             int *endOffset) const {
  // Lines are the engine's, as laid out (engine protocol §14.7 item 2); characters, words, sentences and paragraphs (one per node) are
  // found in the text by Qt.
  const DocumentCanvas *canvas = owner_.canvas();
  if (boundaryType != QAccessible::LineBoundary || canvas == nullptr) {
    return QAccessibleTextInterface::textAtOffset(offset, boundaryType, startOffset, endOffset);
  }
  return owner_.lineText(canvas->accessibleText().lineAt(offset), startOffset, endOffset);
}

QString CanvasAccessible::Text::text(int startOffset, int endOffset) const {
  const DocumentCanvas *canvas = owner_.canvas();
  if (canvas == nullptr) {
    return {};
  }
  const QString &all = canvas->accessibleText().text();
  const auto start = std::clamp<qsizetype>(startOffset, 0, all.size());
  const auto end = std::clamp<qsizetype>(endOffset, start, all.size());
  return all.mid(start, end - start);
}

int CanvasAccessible::Text::characterCount() const {
  const DocumentCanvas *canvas = owner_.canvas();
  return canvas == nullptr ? 0 : static_cast<int>(canvas->accessibleText().text().size());
}

QRect CanvasAccessible::Text::characterRect(int offset) const {
  const DocumentCanvas *canvas = owner_.canvas();
  if (canvas == nullptr) {
    return {};
  }
  const auto box = canvas->accessibleText().characterBox(offset);
  const auto itemRect = box ? canvas->itemRectFor(box->page, box->rect) : std::nullopt;
  return itemRect ? screenRect(*canvas, *itemRect) : QRect();
}

int CanvasAccessible::Text::offsetAtPoint(const QPoint &point) const {
  // Hit-testing belongs to the engine (engine protocol §7), but this answer cannot wait for query.hit: it comes from the engine's character
  // boxes, which the engine sends for that purpose (§14.4).
  const DocumentCanvas *canvas = owner_.canvas();
  if (canvas == nullptr || canvas->window() == nullptr) {
    return -1;
  }
  return canvas->characterAt(canvas->mapFromGlobal(QPointF(point)));
}

void CanvasAccessible::Text::scrollToSubstring(int startIndex, int /*endIndex*/) {
  DocumentCanvas *canvas = owner_.canvas();
  if (canvas == nullptr) {
    return;
  }
  const auto box = canvas->accessibleText().characterBox(startIndex);
  if (const auto itemRect = box ? canvas->itemRectFor(box->page, box->rect) : std::nullopt) {
    canvas->revealItemRect(*itemRect);
  }
}

QString CanvasAccessible::Text::attributes(int offset, int *startOffset, int *endOffset) const {
  // The language and the direction of the stretch around the offset: a node's own, inherited from the nodes above it, or a run's (engine
  // protocol §14.7 item 2), in IAccessible2's form.
  const DocumentCanvas *canvas = owner_.canvas();
  if (canvas == nullptr) {
    *startOffset = offset;
    *endOffset = offset;
    return {};
  }
  const AccessibleText::Attributes attributes = canvas->accessibleText().attributesAt(offset);
  *startOffset = attributes.start;
  *endOffset = attributes.end;
  return attributeText(attributes.lang, attributes.dir);
}

void CanvasAccessible::EditableText::deleteText(int startOffset, int endOffset) { owner_.replace(startOffset, endOffset, QString()); }

void CanvasAccessible::EditableText::insertText(int offset, const QString &text) { owner_.replace(offset, offset, text); }

void CanvasAccessible::EditableText::replaceText(int startOffset, int endOffset, const QString &text) {
  owner_.replace(startOffset, endOffset, text);
}

QStringList CanvasAccessible::Action::actionNames() const { return {setFocusAction()}; }

void CanvasAccessible::Action::doAction(const QString &actionName) {
  if (DocumentCanvas *canvas = owner_.canvas(); canvas != nullptr && actionName == setFocusAction()) {
    canvas->forceActiveFocus(Qt::OtherFocusReason);
  }
}

QStringList CanvasAccessible::Action::keyBindingsForAction(const QString & /*actionName*/) const { return {}; }

QList<QAccessible::Attribute> CanvasAccessible::Attributes::attributeKeys() const {
  const DocumentCanvas *canvas = owner_.canvas();
  if (canvas == nullptr || canvas->accessibleText().language().isEmpty()) {
    return {};
  }
  return {QAccessible::Attribute::Locale};
}

QVariant CanvasAccessible::Attributes::attributeValue(QAccessible::Attribute key) const {
  // The document's language, the document node's (engine protocol §14.7 item 2): screen readers on Windows and macOS read the object's
  // language from it.
  const DocumentCanvas *canvas = owner_.canvas();
  if (key != QAccessible::Attribute::Locale || canvas == nullptr || canvas->accessibleText().language().isEmpty()) {
    return {};
  }
  return QLocale(canvas->accessibleText().language());
}

} // namespace bayan
