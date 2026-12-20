// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2025
#pragma once

#include "base/basic_types.h"
#include "data/data_msg_id.h"

#include <QStringList>
#include <vector>

class History;

namespace Main {
class Session;
} // namespace Main

namespace AyuAutoReply {

struct SavedQuickReply {
	QString name;
	MsgId headerId = 0;
	MsgId primaryTextId = 0;
	QString previewText;
	int messageCount = 0;
	bool isMedia = false;
	bool isTagStyle = false;
	std::vector<MsgId> allMessageIds;
};

// Call once per session when it is ready (logged in).
void initForSession(not_null<Main::Session*> session);

// Send a quick reply shortcut immediately (Premium API if available, else
// ShortcutMessages replay, else Saved Messages forward). Works even when
// AutoReply is disabled.
void sendQuickReply(
	not_null<Main::Session*> session,
	not_null<History*> history,
	const QString &shortcutName,
	Fn<void(bool)> done = nullptr);

// Cached / discovered Saved Messages & AutoReply shortcut names for autocomplete.
[[nodiscard]] QStringList knownSavedShortcutNames(
	not_null<Main::Session*> session);
[[nodiscard]] bool hasKnownQuickReply(
	not_null<Main::Session*> session,
	const QString &name);
[[nodiscard]] rpl::producer<> savedQuickRepliesChanged(
	not_null<Main::Session*> session);

// Fetch & manage Saved Messages Quick Replies (non-Premium fallback).
void loadSavedQuickReplies(
	not_null<Main::Session*> session,
	Fn<void(std::vector<SavedQuickReply>)> done = nullptr);
void saveSavedQuickReply(
	not_null<Main::Session*> session,
	const QString &originalName,
	const QString &newName,
	const QString &text,
	const QStringList &mediaPaths = {},
	Fn<void(bool ok, MsgId headerId, QString error)> done = nullptr);
void deleteSavedQuickReply(
	not_null<Main::Session*> session,
	const QString &name,
	Fn<void(bool ok)> done = nullptr);

} // namespace AyuAutoReply
