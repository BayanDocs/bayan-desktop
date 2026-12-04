// The platform's clipboard as the engine protocol exchanges it (engine protocol §14.5, ADR-0006 decision 3).
//
// The shell carries out the user's copy, cut and paste, from the platform's clipboard keys that the UI manifest reserves and from the
// manifest's commands with shell_action (DocumentSession). It hands the clipboard's bytes to the engine, and the engine's bytes to the
// clipboard, unchanged, for the formats that both sides list: the shell in hello's capabilities.clipboard_formats (shellFormats), the
// engine in welcome.clipboard_formats. Text is UTF-8, which Qt converts from and to the platform's text encoding: on Windows with its line
// breaks (CRLF read as LF, LF written as CRLF), and on X11 sometimes without a trailing zero byte. Nothing else is converted, and nothing
// is decoded, parsed or cleaned here, because clipboard contents are hostile input that only the engine reads.
//
// The shell lists only the formats that QMimeData gives as the platform's clipboard holds them, apart from that conversion of text, on
// Windows, macOS and Linux alike: in v1, text/plain. It never lists a format that Qt makes by decoding another, such as the image/png that
// Qt makes from a Windows bitmap, the text/html that it cuts out of Windows' CF_HTML or the text/html that it makes from macOS's RTF, so
// such a format is never asked for, written or passed on. A format of the platform that Qt does not give raw gets its name here when the
// engine first reads it (§14.5).
//
// The clipboard is read only for the user's own paste (threat T18), and only the formats of both lists are asked for.

#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QtTypes>

#include <memory>
#include <vector>

class QMimeData;

namespace bayan::clipboard {

// The largest format passed to the engine: the size of a blob (engine protocol §13). A larger one is left out.
inline constexpr qsizetype kMaxItemBytes = qsizetype{64} * 1024 * 1024;

// One format of clipboard content, as raw bytes.
struct Item {
  QString mime;
  QByteArray bytes;
  friend bool operator==(const Item &, const Item &) = default;
};

// The formats the shell reads from and writes to the platform's clipboard as raw bytes: hello's capabilities.clipboard_formats.
[[nodiscard]] QStringList shellFormats();
// The formats exchanged with an engine that lists engineFormats: those that both lists hold, in the engine's order of preference, each
// once.
[[nodiscard]] QStringList exchangedFormats(const QStringList &engineFormats);
// The bytes of each of formats that data holds, in that order, as QMimeData gives them; a format larger than kMaxItemBytes is left out.
// Asks data for nothing else.
[[nodiscard]] std::vector<Item> read(const QMimeData &data, const QStringList &formats);
// Clipboard content holding, unchanged, the first item of each format that formats lists; nullptr if there is none.
[[nodiscard]] std::unique_ptr<QMimeData> mimeData(const std::vector<Item> &items, const QStringList &formats);

} // namespace bayan::clipboard
