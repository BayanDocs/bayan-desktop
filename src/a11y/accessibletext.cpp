#include "accessibletext.h"

#include <QtCore/QChar>

#include <algorithm>
#include <iterator>
#include <ranges>

namespace bayan {
namespace {

// Whether an offset falls between the two code units of a surrogate pair.
bool splitsSurrogatePair(const QString &text, qsizetype offset) {
  return offset > 0 && offset < text.size() && text.at(offset).isLowSurrogate() && text.at(offset - 1).isHighSurrogate();
}

} // namespace

AccessibleText::AccessibleText(const protocol::AccessibleTree &tree)
    : name_(tree.root().name), language_(tree.root().lang), direction_(tree.root().dir) {
  // Depth first, each node before its children, as the engine lists them: the reading order. Each node inherits the language and the
  // direction of the nodes above it unless it sets its own (§14.7 item 2).
  struct Pending {
    quint64 id = 0;
    QString lang;
    std::optional<protocol::TextDirection> dir;
  };
  std::vector<Pending> pending{{.id = tree.root().id, .lang = {}, .dir = std::nullopt}};
  while (!pending.empty()) {
    const Pending current = std::move(pending.back());
    pending.pop_back();
    const protocol::AccessibleNode *node = tree.find(current.id);
    if (node == nullptr) {
      continue;
    }
    const QString lang = node->lang.isEmpty() ? current.lang : node->lang;
    const std::optional<protocol::TextDirection> dir = node->dir ? node->dir : current.dir;
    for (const quint64 child : std::views::reverse(node->children)) {
      pending.push_back({.id = child, .lang = lang, .dir = dir});
    }
    if (node->hasText) {
      addSegment(*node, lang, dir);
    }
  }
}

void AccessibleText::addSegment(const protocol::AccessibleNode &node, const QString &lang, std::optional<protocol::TextDirection> dir) {
  if (!segments_.empty()) {
    // One node per paragraph: the bridges and the screen readers find paragraphs by their line breaks. The line break between two nodes
    // has the attributes of the node before it.
    const Segment &previous = segments_.back();
    addAttributes(previous.end(), previous.end() + 1, previous.lang, previous.dir);
    text_.append(u'\n');
  }
  const auto start = static_cast<int>(text_.size());
  segments_.push_back(Segment{
      .node = node.id,
      .role = node.role,
      .start = start,
      .length = static_cast<int>(node.text.size()),
      .editable = node.editable,
      .bounds = node.bounds,
      .chars = node.chars,
      .lang = lang,
      .dir = dir,
  });
  text_.append(node.text);
  // The node's text, with the attributes of its runs where they differ from the node's.
  int position = start;
  for (const protocol::TextRun &run : node.runs) {
    addAttributes(position, start + run.start, lang, dir);
    addAttributes(start + run.start, start + run.end, run.lang.isEmpty() ? lang : run.lang, run.dir ? run.dir : dir);
    position = start + run.end;
  }
  addAttributes(position, segments_.back().end(), lang, dir);
  // The node's lines, or the whole node as one line where the engine gives none.
  if (node.lineStarts.empty()) {
    lineStarts_.push_back(start);
  }
  for (const int lineStart : node.lineStarts) {
    lineStarts_.push_back(start + lineStart);
  }
}

void AccessibleText::addAttributes(int start, int end, const QString &lang, std::optional<protocol::TextDirection> dir) {
  if (start >= end) {
    return;
  }
  if (!attributes_.empty() && attributes_.back().end == start && attributes_.back().lang == lang && attributes_.back().dir == dir) {
    attributes_.back().end = end;
    return;
  }
  attributes_.push_back(Attributes{.start = start, .end = end, .lang = lang, .dir = dir});
}

const AccessibleText::Segment *AccessibleText::segmentAt(int offset) const {
  // The first segment whose end is at or after the offset.
  const auto found = std::ranges::lower_bound(segments_, offset, std::less<>(), &Segment::end);
  if (found == segments_.end() || offset < found->start) {
    return nullptr;
  }
  return &*found;
}

const AccessibleText::Segment *AccessibleText::segmentOf(quint64 node) const {
  const auto found = std::ranges::find(segments_, node, &Segment::node);
  return found == segments_.end() ? nullptr : &*found;
}

std::optional<int> AccessibleText::offsetOf(quint64 node, int nodeOffset) const {
  const Segment *segment = segmentOf(node);
  if (segment == nullptr) {
    return std::nullopt;
  }
  return segment->start + std::clamp(nodeOffset, 0, segment->length);
}

std::optional<protocol::TextPosition> AccessibleText::positionAt(int offset) const {
  const Segment *segment = segmentAt(offset);
  if (segment == nullptr) {
    return std::nullopt;
  }
  const int local = offset - segment->start - (splitsSurrogatePair(text_, offset) ? 1 : 0);
  return protocol::TextPosition{.node = segment->node, .offset = local};
}

std::optional<protocol::TextReplace> AccessibleText::editableRange(int start, int end) const {
  const auto [from, to] = std::minmax(start, end);
  const Segment *segment = segmentAt(from);
  if (segment == nullptr || !segment->editable || to > segment->end()) {
    return std::nullopt;
  }
  return protocol::TextReplace{
      .node = segment->node,
      .start = from - segment->start - (splitsSurrogatePair(text_, from) ? 1 : 0),
      .end = to - segment->start + (splitsSurrogatePair(text_, to) ? 1 : 0),
  };
}

std::optional<protocol::PageRect> AccessibleText::characterBox(int offset) const {
  const Segment *segment = segmentAt(offset);
  if (segment == nullptr || !segment->bounds) {
    return std::nullopt;
  }
  const int local = offset - segment->start;
  for (const protocol::CharBox &box : segment->chars) {
    if (local >= box.start && local < box.end) {
      return protocol::PageRect{.page = segment->bounds->page, .rect = box.rect};
    }
  }
  if (local == segment->length) {
    // The end of the line: a zero-width box after the last character, or at the start of the node's box if it has no characters.
    protocol::BluRect end = segment->bounds->rect;
    if (!segment->chars.empty()) {
      end = segment->chars.back().rect;
      end.x = end.right();
    }
    end.width = 0;
    return protocol::PageRect{.page = segment->bounds->page, .rect = end};
  }
  return std::nullopt;
}

int AccessibleText::characterAt(int page, qint64 x, qint64 y) const {
  for (const Segment &segment : segments_) {
    if (!segment.bounds || segment.bounds->page != page) {
      continue;
    }
    for (const protocol::CharBox &box : segment.chars) {
      const protocol::BluRect &rect = box.rect;
      if (x >= rect.x && x < rect.right() && y >= rect.y && y < rect.bottom()) {
        return segment.start + box.start;
      }
    }
  }
  return -1;
}

AccessibleText::Attributes AccessibleText::attributesAt(int offset) const {
  if (attributes_.empty()) {
    return Attributes{.start = 0, .end = static_cast<int>(text_.size()), .lang = language_, .dir = direction_};
  }
  // The end of the text has the attributes of its last character.
  const int at = std::clamp(offset, 0, static_cast<int>(text_.size()) - 1);
  const auto after = std::ranges::upper_bound(attributes_, at, std::less<>(), &Attributes::start);
  return *std::prev(after);
}

qsizetype AccessibleText::lineIndexOf(int offset) const {
  if (lineStarts_.empty() || offset < 0 || offset > text_.size()) {
    return -1;
  }
  return std::distance(lineStarts_.begin(), std::ranges::upper_bound(lineStarts_, offset)) - 1;
}

std::optional<AccessibleText::Range> AccessibleText::line(qsizetype index) const {
  if (index < 0 || index >= std::ssize(lineStarts_)) {
    return std::nullopt;
  }
  const auto position = static_cast<std::size_t>(index);
  const int end = position + 1 < lineStarts_.size() ? lineStarts_.at(position + 1) : static_cast<int>(text_.size());
  return Range{.start = lineStarts_.at(position), .end = end};
}

std::optional<AccessibleText::Range> AccessibleText::lineAt(int offset) const { return line(lineIndexOf(offset)); }

std::optional<AccessibleText::Range> AccessibleText::lineBefore(int offset) const {
  const qsizetype index = lineIndexOf(offset);
  return index < 0 ? std::nullopt : line(index - 1);
}

std::optional<AccessibleText::Range> AccessibleText::lineAfter(int offset) const {
  const qsizetype index = lineIndexOf(offset);
  return index < 0 ? std::nullopt : line(index + 1);
}

AccessibleText::Change AccessibleText::difference(const QString &before, const QString &after) {
  const qsizetype shorter = std::min(before.size(), after.size());
  qsizetype prefix = 0;
  while (prefix < shorter && before.at(prefix) == after.at(prefix)) {
    ++prefix;
  }
  qsizetype suffix = 0;
  while (suffix < shorter - prefix && before.at(before.size() - 1 - suffix) == after.at(after.size() - 1 - suffix)) {
    ++suffix;
  }
  // Never split a surrogate pair at either end of the change.
  if (prefix > 0 && prefix < before.size() && before.at(prefix).isLowSurrogate()) {
    --prefix;
  }
  if (suffix > 0 && before.size() - suffix > prefix && before.at(before.size() - suffix).isLowSurrogate()) {
    --suffix;
  }
  return {
      .position = static_cast<int>(prefix),
      .removed = before.mid(prefix, before.size() - prefix - suffix),
      .inserted = after.mid(prefix, after.size() - prefix - suffix),
  };
}

} // namespace bayan
