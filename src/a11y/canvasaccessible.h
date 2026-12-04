// The document canvas's accessibility interface: what screen readers see of the document (DESK-002, DESK-005, ADR-0013 §6, ADR-0020 §3).
//
// The canvas draws pixels, so Qt cannot know its text by itself. When a screen reader (through UI Automation on Windows, NSAccessibility on
// macOS or AT-SPI on Linux) asks about the canvas, Qt asks the factories installed with QAccessible::installFactory; ours answers with this
// interface. It presents the engine's accessibility tree as one multi-line editable text (AccessibleText): screen readers read it by
// character, word, line (the engine's lines, engine protocol §14.7 item 2) and paragraph, follow the caret and the selection, learn where
// each character is on the screen and which character lies at a point (from the engine's character boxes, §14.4), and the language and
// direction of each stretch of text. Moving the caret, selecting and editing through accessibility reach the engine as input.select and
// input.text with the range they replace (§14.4), because the engine decides what they do; the interface reports the engine's caret and
// selection, never its own.
//
// What Qt's platform bridges pass on (Qt 6.12): the text, lines, caret, selection, character rectangles, offsetAtPoint and editing reach
// all three platforms. The text attributes, in IAccessible2's form ("language:ar;writing-mode:rl;"), reach AT-SPI on Linux, which turns
// writing-mode into its direction attribute; Qt's UI Automation and macOS bridges do not ask for them, and take only the object's language,
// which the attributes interface gives from the document node's (UI Automation's Culture property; NSAccessibilityLanguageAttribute from
// macOS 26 on). Qt has no text direction for an object as a whole: the document node's direction is the direction of every stretch that
// sets none of its own.

#pragma once

#include "accessibletext.h"
#include "protocol.h"

#include <QtGui/QAccessible>
#include <QtGui/QAccessibleActionInterface>
#include <QtGui/QAccessibleEditableTextInterface>
#include <QtGui/QAccessibleObject>
#include <QtGui/QAccessibleTextInterface>

#include <optional>

namespace bayan {

class DocumentCanvas;

// Answers Qt's question "which accessibility interface does this object have?" for document canvases, and nothing else.
QAccessibleInterface *canvasAccessibleFactory(const QString &className, QObject *object);
// Installs the factory (installing it again does nothing).
void installCanvasAccessibleFactory();

// The interface of one canvas. Qt's accessibility interfaces (text, editable text, actions, attributes) are classes with virtual functions;
// each is implemented by a member object of its own, which interface_cast hands out, so that no class inherits more than one of them.
class CanvasAccessible final : public QAccessibleObject {
public:
  explicit CanvasAccessible(DocumentCanvas *canvas);

  // QAccessibleInterface
  [[nodiscard]] bool isValid() const override;
  [[nodiscard]] QWindow *window() const override;
  [[nodiscard]] QAccessibleInterface *parent() const override;
  [[nodiscard]] QAccessibleInterface *child(int index) const override;
  [[nodiscard]] int childCount() const override;
  [[nodiscard]] int indexOfChild(const QAccessibleInterface *child) const override;
  [[nodiscard]] QAccessibleInterface *childAt(int x, int y) const override;
  [[nodiscard]] QString text(QAccessible::Text type) const override;
  void setText(QAccessible::Text type, const QString &text) override;
  [[nodiscard]] QRect rect() const override;
  [[nodiscard]] QAccessible::Role role() const override;
  [[nodiscard]] QAccessible::State state() const override;
  [[nodiscard]] void *interface_cast(QAccessible::InterfaceType type) override;

  // The text attributes of a stretch, in IAccessible2's form, which Qt's bridges read: "language:<BCP 47 tag>;" and "writing-mode:lr;" or
  // "writing-mode:rl;" where they are known.
  [[nodiscard]] static QString attributeText(const QString &lang, std::optional<protocol::TextDirection> dir);

private:
  // The document's text: reading by character, word and line, the caret, the selection, attributes, and where characters are on the
  // screen.
  class Text final : public QAccessibleTextInterface {
  public:
    explicit Text(const CanvasAccessible &owner) : owner_(owner) {}
    void selection(int selectionIndex, int *startOffset, int *endOffset) const override;
    [[nodiscard]] int selectionCount() const override;
    void addSelection(int startOffset, int endOffset) override;
    void removeSelection(int selectionIndex) override;
    void setSelection(int selectionIndex, int startOffset, int endOffset) override;
    [[nodiscard]] int cursorPosition() const override;
    void setCursorPosition(int position) override;
    [[nodiscard]] QString text(int startOffset, int endOffset) const override;
    [[nodiscard]] QString textBeforeOffset(int offset, QAccessible::TextBoundaryType boundaryType, int *startOffset,
                                           int *endOffset) const override;
    [[nodiscard]] QString textAfterOffset(int offset, QAccessible::TextBoundaryType boundaryType, int *startOffset,
                                          int *endOffset) const override;
    [[nodiscard]] QString textAtOffset(int offset, QAccessible::TextBoundaryType boundaryType, int *startOffset,
                                       int *endOffset) const override;
    [[nodiscard]] int characterCount() const override;
    [[nodiscard]] QRect characterRect(int offset) const override;
    [[nodiscard]] int offsetAtPoint(const QPoint &point) const override;
    void scrollToSubstring(int startIndex, int endIndex) override;
    [[nodiscard]] QString attributes(int offset, int *startOffset, int *endOffset) const override;

  private:
    const CanvasAccessible &owner_;
  };

  // Editing through accessibility (dictation, assistive input), relayed to the engine as input.text with the range it replaces.
  class EditableText final : public QAccessibleEditableTextInterface {
  public:
    explicit EditableText(const CanvasAccessible &owner) : owner_(owner) {}
    void deleteText(int startOffset, int endOffset) override;
    void insertText(int offset, const QString &text) override;
    void replaceText(int startOffset, int endOffset, const QString &text) override;

  private:
    const CanvasAccessible &owner_;
  };

  // The one action: moving the keyboard focus to the document.
  class Action final : public QAccessibleActionInterface {
  public:
    explicit Action(const CanvasAccessible &owner) : owner_(owner) {}
    [[nodiscard]] QStringList actionNames() const override;
    void doAction(const QString &actionName) override;
    [[nodiscard]] QStringList keyBindingsForAction(const QString &actionName) const override;

  private:
    const CanvasAccessible &owner_;
  };

  // The object's language: the document node's.
  class Attributes final : public QAccessibleAttributesInterface {
  public:
    explicit Attributes(const CanvasAccessible &owner) : owner_(owner) {}
    [[nodiscard]] QList<QAccessible::Attribute> attributeKeys() const override;
    [[nodiscard]] QVariant attributeValue(QAccessible::Attribute key) const override;

  private:
    const CanvasAccessible &owner_;
  };

  [[nodiscard]] DocumentCanvas *canvas() const;
  // The caret's offset in the whole text.
  [[nodiscard]] int cursorPosition() const;
  // Sends input.select for the selection from anchor to focus, offsets of the whole text, a caret where they are equal.
  void select(int anchor, int focus) const;
  // Sends input.text for text that replaces the whole text from start to end, in an editable node; nothing for text that is not editable.
  void replace(int start, int end, const QString &text) const;
  // The line of the whole text that a line query asks for, with its offsets, or nothing with -1 for both.
  [[nodiscard]] QString lineText(const std::optional<AccessibleText::Range> &line, int *startOffset, int *endOffset) const;

  Text text_{*this};
  EditableText editableText_{*this};
  Action action_{*this};
  Attributes attributes_{*this};
};

} // namespace bayan
