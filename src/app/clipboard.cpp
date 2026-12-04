#include "clipboard.h"

#include <QtCore/QMimeData>

#include <utility>

using namespace Qt::StringLiterals;

namespace bayan::clipboard {

QStringList shellFormats() {
  // Plain text: Qt gives and takes it as UTF-8 on every platform, converted from and to the platform's own text (CF_UNICODETEXT on
  // Windows, the pasteboard's UTF-8 or UTF-16 text on macOS, UTF8_STRING and its relatives on X11 and Wayland).
  return {u"text/plain"_s};
}

QStringList exchangedFormats(const QStringList &engineFormats) {
  const QStringList shell = shellFormats();
  QStringList formats;
  for (const QString &format : engineFormats) {
    if (shell.contains(format) && !formats.contains(format)) {
      formats.append(format);
    }
  }
  return formats;
}

std::vector<Item> read(const QMimeData &data, const QStringList &formats) {
  std::vector<Item> items;
  for (const QString &format : formats) {
    if (!data.hasFormat(format)) {
      continue;
    }
    QByteArray bytes = data.data(format);
    if (bytes.size() <= kMaxItemBytes) {
      items.push_back(Item{.mime = format, .bytes = std::move(bytes)});
    }
  }
  return items;
}

std::unique_ptr<QMimeData> mimeData(const std::vector<Item> &items, const QStringList &formats) {
  auto data = std::make_unique<QMimeData>();
  QStringList written;
  for (const Item &item : items) {
    if (formats.contains(item.mime) && !written.contains(item.mime)) {
      data->setData(item.mime, item.bytes);
      written.append(item.mime);
    }
  }
  if (written.isEmpty()) {
    return nullptr;
  }
  return data;
}

} // namespace bayan::clipboard
