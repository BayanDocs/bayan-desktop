// The document's text as the desktop's screen readers read it (DESK-002, DESK-005, ADR-0020 §3).
//
// The engine describes the document as an accessibility tree (engine protocol §6.6, §14.7): headings, paragraphs, lists, tables and the
// text of each, with the box of every character, each node's language and direction (which its descendants inherit unless they set their
// own), the parts of its text in another language or direction (runs), and where its lines start as laid out. The desktop's first bridge
// exposes the whole document as one multi-line text, the way a text editor does: the text of every node that has text, in the tree's
// reading order, one node per paragraph, separated by line breaks. Qt's platform bridges then give screen readers the usual text navigation
// (by character, word, line and paragraph) on Windows (UI Automation's text pattern), macOS (NSAccessibility's text attributes) and Linux
// (AT-SPI's text interface). This class builds that text and maps between its offsets and the engine's nodes: positions for the caret and
// selections, ranges for edits, the character at a point from the engine's character boxes, each stretch's language and direction, and the
// engine's lines. It adds nothing that is not in the tree. The report (DESK-002) compares this with exposing each node as its own object.

#pragma once

#include "protocol.h"

#include <QtCore/QString>
#include <QtCore/QtTypes>

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

namespace bayan {

class AccessibleText {
public:
  // One node's text inside the whole text.
  struct Segment {
    quint64 node = 0;
    protocol::Role role = protocol::Role::Other;
    // Where the node's text starts in the whole text, and its length, in UTF-16 code units.
    int start = 0;
    int length = 0;
    bool editable = false;
    // The node's box, and the box of each of its characters, on the page of the box.
    std::optional<protocol::PageRect> bounds;
    std::vector<protocol::CharBox> chars;
    // The node's language and direction: its own, or those of the nearest node above it that sets them (§14.7 item 2); empty and none
    // where no node does.
    QString lang;
    std::optional<protocol::TextDirection> dir;

    [[nodiscard]] int end() const { return start + length; }
  };

  // A stretch of the whole text, from start to end, with its language and direction (§14.7 item 2).
  struct Attributes {
    int start = 0;
    int end = 0;
    QString lang;
    std::optional<protocol::TextDirection> dir;
    friend bool operator==(const Attributes &, const Attributes &) = default;
  };

  // A stretch of the whole text, such as a line.
  struct Range {
    int start = 0;
    int end = 0;
    friend bool operator==(const Range &, const Range &) = default;
  };

  // A selected range of the whole text: the anchor stays when the selection is extended, the focus is where the caret is (§14.4).
  struct Selection {
    int anchor = 0;
    int focus = 0;
    // The range from its smaller end to its larger one.
    [[nodiscard]] std::pair<int, int> ordered() const { return std::minmax(anchor, focus); }
    friend bool operator==(const Selection &, const Selection &) = default;
  };

  // The change between two versions of the text, for the screen readers' text-changed events.
  struct Change {
    int position = 0;
    QString removed{};
    QString inserted{};
  };

  AccessibleText() = default;
  explicit AccessibleText(const protocol::AccessibleTree &tree);

  [[nodiscard]] const QString &text() const { return text_; }
  // The root node's accessible name ("BayanDocs mock document" for the mock document), or an empty string.
  [[nodiscard]] const QString &name() const { return name_; }
  // The document's language and direction: the root's, which the engine always gives the document node; empty and none from an engine
  // before CORE-014, and before the tree arrives.
  [[nodiscard]] const QString &language() const { return language_; }
  [[nodiscard]] std::optional<protocol::TextDirection> direction() const { return direction_; }
  [[nodiscard]] const std::vector<Segment> &segments() const { return segments_; }
  [[nodiscard]] bool isEmpty() const { return segments_.empty(); }

  // The segment that holds an offset of the whole text. The offset just after a segment's last character (where its line ends) belongs to
  // that segment. nullptr if there is none.
  [[nodiscard]] const Segment *segmentAt(int offset) const;
  [[nodiscard]] const Segment *segmentOf(quint64 node) const;
  // The offset in the whole text of an offset in a node's text, or nothing if the node has no text here.
  [[nodiscard]] std::optional<int> offsetOf(quint64 node, int nodeOffset) const;
  // The text position (§14.4) of an offset of the whole text: its node and the offset in that node's text, moved to the start of a
  // surrogate pair whose middle it falls in. Nothing for an offset that no segment holds.
  [[nodiscard]] std::optional<protocol::TextPosition> positionAt(int offset) const;
  // The range of a node's text that the whole text's range from start to end (in either order) is, for input.text's replace (§14.4): both
  // ends in one editable segment, widened to whole characters where an end would split a surrogate pair. Nothing otherwise: text that is
  // not editable cannot be edited.
  [[nodiscard]] std::optional<protocol::TextReplace> editableRange(int start, int end) const;
  // The page and box of the character at an offset. At the end of a segment, a zero-width box after its last character.
  [[nodiscard]] std::optional<protocol::PageRect> characterBox(int offset) const;
  // The character whose box holds a point of a page, in BLU, as an offset of the whole text; -1 if there is none. Boxes hold their left
  // and top edges, but not their right and bottom ones (engine protocol §14.4).
  [[nodiscard]] int characterAt(int page, qint64 x, qint64 y) const;
  // The language and direction at an offset, with the largest stretch around it that has the same ones: a node's own, or a run's where
  // the run differs. A line break between two nodes has the attributes of the node before it, and the end of the text those of its last
  // character. Without text, the document's, over nothing.
  [[nodiscard]] Attributes attributesAt(int offset) const;
  // The lines of the whole text: each node's lines where line_starts gives them (§14.7 item 2), otherwise the node's whole text as one
  // line, each line running to the start of the next, so that a node's last line holds the line break after it. The line that holds an
  // offset (the end of the text belongs to the last line), the line before it and the line after it; nothing if there is none.
  [[nodiscard]] std::optional<Range> lineAt(int offset) const;
  [[nodiscard]] std::optional<Range> lineBefore(int offset) const;
  [[nodiscard]] std::optional<Range> lineAfter(int offset) const;

  // The smallest single change that turns before into after.
  [[nodiscard]] static Change difference(const QString &before, const QString &after);

private:
  // The index of the line that holds an offset in lineStarts_, or -1.
  [[nodiscard]] qsizetype lineIndexOf(int offset) const;
  [[nodiscard]] std::optional<Range> line(qsizetype index) const;
  // Adds a node's text after the text so far, with its language and direction (its own or inherited), its runs and its lines.
  void addSegment(const protocol::AccessibleNode &node, const QString &lang, std::optional<protocol::TextDirection> dir);
  // Adds a stretch of attributes after the last one, or extends the last one if it has the same language and direction.
  void addAttributes(int start, int end, const QString &lang, std::optional<protocol::TextDirection> dir);

  QString text_;
  QString name_;
  QString language_;
  std::optional<protocol::TextDirection> direction_;
  std::vector<Segment> segments_;
  // Stretches of the same attributes, in order, covering the whole text.
  std::vector<Attributes> attributes_;
  // Where each line starts in the whole text, in increasing order.
  std::vector<int> lineStarts_;
};

} // namespace bayan
