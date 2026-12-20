// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2025
#include "ayu_autoreply.h"

#include "ayu_settings.h"

#include "apiwrap.h"
#include "api/api_common.h"
#include "api/api_send_progress.h"
#include "api/api_sending.h"
#include "api/api_text_entities.h"
#include "base/random.h"
#include "core/application.h"
#include "data/data_session.h"
#include "data/data_changes.h"
#include "data/data_histories.h"
#include "data/data_msg_id.h"
#include "storage/localimageloader.h"
#include "storage/storage_media_prepare.h"
#include "ui/chat/attach/attach_prepare.h"
#include "ui/chat/attach/attach_send_files_way.h"
#include "styles/style_boxes.h"
#include "data/data_types.h"
#include "data/data_user.h"
#include "data/data_photo.h"
#include "data/data_document.h"
#include "data/business/data_shortcut_messages.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/view/history_view_element.h"
#include "main/main_session.h"
#include "ui/text/text_entity.h"

#include "ayu/utils/telegram_helpers.h"

#include <QStringList>
#include <QRegularExpression>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <random>
#include <functional>
#include <memory>
#include <QDateTime>

namespace AyuAutoReply {

namespace {

// Set of peer IDs we have already replied to in this session so we don't
// send duplicate auto-replies while a delayed reply is still pending.
using SessionId = uint64;
using PeerId = uint64;
std::unordered_map<SessionId, std::unordered_set<PeerId>> _pendingReplies;

// Peers to which we have already sent the first-message quick reply this session.
std::unordered_map<SessionId, std::unordered_set<PeerId>> _firstMessageSent;

// Peers that sent an image/photo — auto-reply is stopped for them for this session.
std::unordered_map<SessionId, std::unordered_set<PeerId>> _stoppedPeers;

// Trigger words already used per peer — each word fires at most once per peer per session.
std::unordered_map<SessionId, std::unordered_map<PeerId, std::unordered_set<QString>>> _usedTriggers;

// ── No-Reply Timeout tracking ──────────────────────────────────────────────
// Timestamp (ms since epoch) of our last outgoing message to each peer.
std::unordered_map<SessionId, std::unordered_map<PeerId, qint64>> _lastOutgoingTime;

// Peers for which we have a pending no-reply timeout check scheduled.
std::unordered_map<SessionId, std::unordered_set<PeerId>> _noReplyPending;

// Peers that already received a no-reply follow-up this session (when oncePerPeer is on).
std::unordered_map<SessionId, std::unordered_set<PeerId>> _noReplyFired;

// Cached Saved Messages Quick Replies per session.
std::unordered_map<SessionId, std::vector<SavedQuickReply>> _savedQuickReplyCache;
std::unordered_map<SessionId, std::shared_ptr<rpl::event_stream<>>> _savedQuickRepliesChanged;

void notifySavedQuickRepliesChanged(SessionId sessionId) {
	const auto i = _savedQuickRepliesChanged.find(sessionId);
	if (i != end(_savedQuickRepliesChanged) && i->second) {
		i->second->fire({});
	}
}

// Forward declarations for persistence functions defined at end of namespace.
void saveState();
void resetPeerTracking(SessionId sessionId, PeerId peerId);

[[nodiscard]] bool markUsedTrigger(SessionId sessionId, PeerId peerId, const QString &triggerWord) {
	auto &perPeer = _usedTriggers[sessionId];
	auto &used = perPeer[peerId];
	if (used.count(triggerWord)) {
		return false;
	}
	used.insert(triggerWord);
	saveState();
	return true;
}

[[nodiscard]] QString normalizedShortcutName(const QString &value) {
	auto result = value.trimmed();
	if (result.startsWith(u'/') || result.startsWith(u'.')) {
		result = result.mid(1).trimmed();
	}
	return result;
}

[[nodiscard]] QStringList configuredShortcutNames(
		const QString &primaryShortcut,
		const QString &extraShortcuts) {
	QStringList result;
	const auto add = [&](const QString &value) {
		const auto normalized = normalizedShortcutName(value);
		if (normalized.isEmpty()) {
			return;
		}
		for (const auto &existing : result) {
			if (!QString::compare(existing, normalized, Qt::CaseInsensitive)) {
				return;
			}
		}
		result.push_back(normalized);
	};
	add(primaryShortcut);
	for (const auto &entry : extraShortcuts.split(
		QRegularExpression(u"[\\s,;|]+"_q),
		Qt::SkipEmptyParts)) {
		add(entry);
	}
	return result;
}

[[nodiscard]] bool markPendingReply(SessionId sessionId, PeerId peerId) {
	auto &pending = _pendingReplies[sessionId];
	if (pending.count(peerId)) {
		return false;
	}
	pending.insert(peerId);
	return true;
}

[[nodiscard]] bool markStoppedPeer(SessionId sessionId, PeerId peerId) {
	auto &stopped = _stoppedPeers[sessionId];
	if (stopped.count(peerId)) {
		return false;
	}
	stopped.insert(peerId);
	saveState();
	return true;
}

[[nodiscard]] bool isPeerStopped(SessionId sessionId, PeerId peerId) {
	const auto i = _stoppedPeers.find(sessionId);
	if (i == end(_stoppedPeers)) {
		return false;
	}
	return i->second.count(peerId) > 0;
}

void clearPendingReply(SessionId sessionId, PeerId peerId) {
	const auto i = _pendingReplies.find(sessionId);
	if (i == end(_pendingReplies)) {
		return;
	}
	i->second.erase(peerId);
	if (i->second.empty()) {
		_pendingReplies.erase(i);
	}
}

[[nodiscard]] BusinessShortcutId lookupShortcutId(
		not_null<Main::Session*> session,
		const QString &name) {
	const auto wanted = normalizedShortcutName(name);
	if (wanted.isEmpty()) {
		return {};
	}
	const auto &list = session->data().shortcutMessages().shortcuts().list;
	for (const auto &[id, shortcut] : list) {
		if (!QString::compare(shortcut.name, wanted, Qt::CaseInsensitive)) {
			return id;
		}
	}
	return {};
}

[[nodiscard]] bool hasAnyImageMedia(not_null<HistoryItem*> item) {
	const auto media = item->media();
	if (!media) {
		return false;
	}
	if (const auto photo = media->photo()) {
		if (!photo->hasVideo()) {
			return true;
		}
	}
	if (const auto document = media->document()) {
		if (document->isImage()) {
			return true;
		}
	}
	return false;
}

// Returns true when the incoming message text matches at least one trigger
// word from the configured list (case-insensitive).
[[nodiscard]] bool matchesTriggerWords(
		const QString &messageText,
		const QString &triggerWords) {
	const auto words = triggerWords.split(
		QRegularExpression(u"[,;|\\n\\r]+"_q),
		Qt::SkipEmptyParts);
	for (const auto &raw : words) {
		const auto word = raw.trimmed();
		if (word.isEmpty()) {
			continue;
		}
		if (messageText.contains(word, Qt::CaseInsensitive)) {
			return true;
		}
	}
	return false;
}

struct AutoReplyRule {
	QString triggerWord;   // lowercase, trimmed
	QString shortcutName;  // already normalised
};

// Parse "autoReplyRules" setting: one rule per line, format "word=shortcut".
// Lines without '=' are ignored.
[[nodiscard]] std::vector<AutoReplyRule> parseAutoReplyRules(const QString &raw) {
	std::vector<AutoReplyRule> result;
	const auto lines = raw.split(
		QRegularExpression(u"[\\n\\r,;|]+"_q),
		Qt::SkipEmptyParts);
	for (const auto &line : lines) {
		const auto eqPos = line.indexOf(u'=');
		if (eqPos < 1) {
			continue; // no '=' or empty key
		}
		AutoReplyRule rule;
		rule.triggerWord = line.left(eqPos).trimmed().toLower();
		rule.shortcutName = line.mid(eqPos + 1).trimmed();
		if (rule.triggerWord.isEmpty()
			|| configuredShortcutNames(rule.shortcutName, QString()).empty()) {
			continue;
		}
		result.push_back(std::move(rule));
	}
	return result;
}

// Find the first rule whose trigger word appears in messageText.
// Returns the normalised shortcut name, or empty string if no rule matches.
[[nodiscard]] QString findMatchingRuleShortcut(
		const std::vector<AutoReplyRule> &rules,
		const QString &messageText) {
	const auto lower = messageText.toLower();
	for (const auto &rule : rules) {
		if (lower.contains(rule.triggerWord)) {
			return rule.shortcutName;
		}
	}
	return {};
}

// ── Saved Messages fallback helpers ───────────────────────────────────────

[[nodiscard]] bool isExactShortcutHeader(
		not_null<HistoryItem*> item,
		const QString &shortcutName) {
	const auto trimmed = item->originalText().text.trimmed();
	if (trimmed.isEmpty()) {
		return false;
	}
	return !trimmed.compare(u"/"_q + shortcutName, Qt::CaseInsensitive)
		|| !trimmed.compare(u"#"_q + shortcutName, Qt::CaseInsensitive);
}

[[nodiscard]] bool hasShortcutTag(
		not_null<HistoryItem*> item,
		const QString &shortcutName) {
	const auto &text = item->originalText().text;
	if (text.isEmpty()) {
		return false;
	}
	const auto pattern = u"(?:^|\\s)[#/]"_q
		+ QRegularExpression::escape(shortcutName)
		+ u"(?:$|[^\\p{L}\\p{N}_])"_q;
	const QRegularExpression re(
		pattern,
		QRegularExpression::CaseInsensitiveOption);
	return re.match(text).hasMatch();
}

void recordMessageIds(
		const MTPmessages_Messages &result,
		const std::shared_ptr<std::unordered_set<MsgId>> &knownIds) {
	result.match([](const MTPDmessages_messagesNotModified &) {
	}, [&](const auto &data) {
		for (const auto &message : data.vmessages().v) {
			const auto id = message.match([](const auto &d) {
				return MsgId(d.vid().v);
			});
			if (IsServerMsgId(id)) {
				knownIds->insert(id);
			}
		}
	});
}

[[nodiscard]] std::vector<not_null<HistoryItem*>> collectLoadedSavedMessages(
		not_null<Main::Session*> session,
		const std::unordered_set<MsgId> &knownIds) {
	std::vector<not_null<HistoryItem*>> result;
	std::unordered_set<MsgId> seenIds;
	const auto selfPeerId = session->userPeerId();

	const auto maybeAdd = [&](HistoryItem *item) {
		if (!item
			|| !item->isRegular()
			|| item->isService()
			|| item->isBusinessShortcut()
			|| !IsServerMsgId(item->id)) {
			return;
		}
		if (seenIds.insert(item->id).second) {
			result.push_back(item);
		}
	};

	for (const auto &id : knownIds) {
		maybeAdd(session->data().message(selfPeerId, id));
	}

	if (const auto selfHistory = session->data().historyLoaded(selfPeerId)) {
		for (const auto &block : selfHistory->blocks) {
			for (const auto &view : block->messages) {
				maybeAdd(view->data());
			}
		}
	}

	std::sort(
		result.begin(),
		result.end(),
		[](not_null<HistoryItem*> a, not_null<HistoryItem*> b) {
			return a->id < b->id;
		});
	return result;
}

[[nodiscard]] std::vector<not_null<HistoryItem*>> expandSavedMessageAlbums(
		const std::vector<not_null<HistoryItem*>> &matched,
		const std::vector<not_null<HistoryItem*>> &pool) {
	std::unordered_set<uint64> groupIds;
	std::unordered_set<MsgId> seenIds;
	std::vector<not_null<HistoryItem*>> result;

	for (const auto item : matched) {
		if (const auto gid = item->groupId().value) {
			groupIds.insert(gid);
		}
		if (seenIds.insert(item->id).second) {
			result.push_back(item);
		}
	}

	if (!groupIds.empty()) {
		for (const auto item : pool) {
			const auto gid = item->groupId().value;
			if (gid && groupIds.count(gid) && seenIds.insert(item->id).second) {
				result.push_back(item);
			}
		}
	}

	std::sort(
		result.begin(),
		result.end(),
		[](not_null<HistoryItem*> a, not_null<HistoryItem*> b) {
			return a->id < b->id;
		});
	return result;
}

[[nodiscard]] std::vector<not_null<HistoryItem*>> findSavedMessagesForShortcut(
		const std::vector<not_null<HistoryItem*>> &pool,
		const QString &shortcutName) {
	// 1. Prefer the most recent "/name" or "#name" header that has replies
	//    (or media attached directly to the header).
	for (auto it = pool.rbegin(); it != pool.rend(); ++it) {
		const auto header = *it;
		if (!isExactShortcutHeader(header, shortcutName)) {
			continue;
		}
		std::unordered_set<MsgId> threadIds{ header->id };
		std::vector<not_null<HistoryItem*>> replies;
		std::unordered_set<MsgId> replyIds;
		bool added = true;
		while (added) {
			added = false;
			for (const auto candidate : pool) {
				if (candidate == header) {
					continue;
				}
				const auto replyTo = candidate->replyToId();
				if (replyTo
					&& threadIds.count(replyTo)
					&& replyIds.insert(candidate->id).second) {
					threadIds.insert(candidate->id);
					replies.push_back(candidate);
					added = true;
				}
			}
		}
		if (!replies.empty()) {
			return expandSavedMessageAlbums(replies, pool);
		}
		if (header->media() != nullptr) {
			return expandSavedMessageAlbums({ header }, pool);
		}
	}

	// 2. Fallback: find the most recent message tagged with "#name" or "/name"
	//    that isn't a bare text-only header.
	for (auto it = pool.rbegin(); it != pool.rend(); ++it) {
		const auto item = *it;
		if (hasShortcutTag(item, shortcutName)
			&& (item->media() != nullptr || !isExactShortcutHeader(item, shortcutName))) {
			return expandSavedMessageAlbums({ item }, pool);
		}
	}

	return {};
}

void forwardSavedMessages(
		not_null<Main::Session*> session,
		not_null<History*> targetHistory,
		std::vector<not_null<HistoryItem*>> items,
		bool requireAutoReplyActive,
		Fn<void(bool)> done) {
	if ((requireAutoReplyActive
			&& !AyuSettings::isAutoReplyActiveForSession(session->uniqueId()))
		|| items.empty()) {
		done(false);
		return;
	}

	Data::ResolvedForwardDraft draft;
	draft.items = std::move(items);
	draft.options = Data::ForwardOptions::NoSenderNames;

	Api::SendAction action(targetHistory);
	action.clearDraft = false;
	action.generateLocal = false;

	session->api().forwardMessages(std::move(draft), action);
	done(true);
}

void sendFromSavedMessages(
		not_null<Main::Session*> session,
		not_null<History*> history,
		QStringList shortcutCandidates,
		int shortcutOffset,
		bool requireAutoReplyActive,
		Fn<void(bool)> done) {
	if ((requireAutoReplyActive
			&& !AyuSettings::isAutoReplyActiveForSession(session->uniqueId()))
		|| shortcutCandidates.empty()) {
		done(false);
		return;
	}

	const auto isAllowed = [=] {
		return !requireAutoReplyActive
			|| AyuSettings::isAutoReplyActiveForSession(session->uniqueId());
	};

	const auto self = session->user();
	const auto knownIds = std::make_shared<std::unordered_set<MsgId>>();

	const auto tryFindAnyLoaded = [=]() -> std::vector<not_null<HistoryItem*>> {
		const auto pool = collectLoadedSavedMessages(session, *knownIds);
		for (int i = 0; i != shortcutCandidates.size(); ++i) {
			const auto &name = shortcutCandidates[
				(shortcutOffset + i) % shortcutCandidates.size()];
			auto matched = findSavedMessagesForShortcut(pool, name);
			if (!matched.empty()) {
				return matched;
			}
		}
		return {};
	};

	auto searchCandidate = std::make_shared<std::function<void(int)>>();
	*searchCandidate = [=](int idx) {
		if (!isAllowed() || idx >= shortcutCandidates.size()) {
			done(false);
			return;
		}
		const auto name = shortcutCandidates[
			(shortcutOffset + idx) % shortcutCandidates.size()];

		session->api().request(MTPmessages_Search(
			MTP_flags(0),
			self->input(),
			MTP_string(name),
			MTP_inputPeerEmpty(),
			MTP_inputPeerEmpty(),
			MTP_vector<MTPReaction>(QVector<MTPReaction>()),
			MTP_int(0),
			MTP_inputMessagesFilterEmpty(),
			MTP_int(0),
			MTP_int(0),
			MTP_int(0),
			MTP_int(0),
			MTP_int(50),
			MTP_int(0),
			MTP_int(0),
			MTP_long(0)
		)).done([=](const MTPmessages_Messages &result) {
			session->data().processExistingMessages(nullptr, result);
			recordMessageIds(result, knownIds);
			if (!isAllowed()) {
				done(false);
				return;
			}

			const auto pool = collectLoadedSavedMessages(session, *knownIds);
			HistoryItem *anchor = nullptr;
			for (auto it = pool.rbegin(); it != pool.rend(); ++it) {
				if (isExactShortcutHeader(*it, name)) {
					anchor = *it;
					break;
				}
			}
			if (!anchor) {
				for (auto it = pool.rbegin(); it != pool.rend(); ++it) {
					if (hasShortcutTag(*it, name) && (*it)->groupId().value) {
						anchor = *it;
						break;
					}
				}
			}

			if (anchor) {
				// Fetch surrounding messages so replies / album siblings near
				// the matched header or tagged message are loaded too.
				session->api().request(MTPmessages_GetHistory(
					self->input(),
					MTP_int(anchor->id),
					MTP_int(0),
					MTP_int(-50),
					MTP_int(100),
					MTP_int(0),
					MTP_int(0),
					MTP_long(0)
				)).done([=](const MTPmessages_Messages &histResult) {
					session->data().processExistingMessages(nullptr, histResult);
					recordMessageIds(histResult, knownIds);
					auto matched = findSavedMessagesForShortcut(
						collectLoadedSavedMessages(session, *knownIds),
						name);
					if (!matched.empty()) {
						forwardSavedMessages(
							session,
							history,
							std::move(matched),
							requireAutoReplyActive,
							done);
					} else {
						(*searchCandidate)(idx + 1);
					}
				}).fail([=](const MTP::Error &) {
					auto matched = findSavedMessagesForShortcut(
						collectLoadedSavedMessages(session, *knownIds),
						name);
					if (!matched.empty()) {
						forwardSavedMessages(
							session,
							history,
							std::move(matched),
							requireAutoReplyActive,
							done);
					} else {
						(*searchCandidate)(idx + 1);
					}
				}).send();
				return;
			}

			auto matched = findSavedMessagesForShortcut(pool, name);
			if (!matched.empty()) {
				forwardSavedMessages(
					session,
					history,
					std::move(matched),
					requireAutoReplyActive,
					done);
			} else {
				(*searchCandidate)(idx + 1);
			}
		}).fail([=](const MTP::Error &) {
			(*searchCandidate)(idx + 1);
		}).send();
	};

	// Fast path: fetch the latest 100 messages in Saved Messages first.
	session->api().request(MTPmessages_GetHistory(
		self->input(),
		MTP_int(0),
		MTP_int(0),
		MTP_int(0),
		MTP_int(100),
		MTP_int(0),
		MTP_int(0),
		MTP_long(0)
	)).done([=](const MTPmessages_Messages &result) {
		session->data().processExistingMessages(nullptr, result);
		recordMessageIds(result, knownIds);
		if (!isAllowed()) {
			done(false);
			return;
		}
		auto matched = tryFindAnyLoaded();
		if (!matched.empty()) {
			forwardSavedMessages(
				session,
				history,
				std::move(matched),
				requireAutoReplyActive,
				done);
			return;
		}
		(*searchCandidate)(0);
	}).fail([=](const MTP::Error &) {
		if (!isAllowed()) {
			done(false);
			return;
		}
		auto matched = tryFindAnyLoaded();
		if (!matched.empty()) {
			forwardSavedMessages(
				session,
				history,
				std::move(matched),
				requireAutoReplyActive,
				done);
			return;
		}
		(*searchCandidate)(0);
	}).send();
}

// ── Saved Messages Quick Reply scanning & CRUD ────────────────────────────

[[nodiscard]] bool isValidShortcutToken(const QString &name) {
	if (name.isEmpty() || name.size() > 32) {
		return false;
	}
	for (const auto &ch : name) {
		if (!ch.isLetterOrNumber()
			&& (ch != QChar('_'))
			&& (ch.unicode() != 0x200c)
			&& (ch.unicode() != 0x00b7)
			&& (ch.unicode() < 0x0d80 || ch.unicode() > 0x0dff)) {
			return false;
		}
	}
	return true;
}

[[nodiscard]] std::vector<SavedQuickReply> scanSavedQuickReplies(
		const std::vector<not_null<HistoryItem*>> &pool) {
	std::vector<SavedQuickReply> result;
	std::unordered_set<QString> seenLowerNames;

	const auto collectRepliesForHeader = [&](not_null<HistoryItem*> header) {
		std::unordered_set<MsgId> threadIds{ header->id };
		std::vector<not_null<HistoryItem*>> replies;
		std::unordered_set<MsgId> replyIds;
		bool added = true;
		while (added) {
			added = false;
			for (const auto candidate : pool) {
				if (candidate == header) {
					continue;
				}
				const auto replyTo = candidate->replyToId();
				if (replyTo
					&& threadIds.count(replyTo)
					&& replyIds.insert(candidate->id).second) {
					threadIds.insert(candidate->id);
					replies.push_back(candidate);
					added = true;
				}
			}
		}
		if (!replies.empty()) {
			return expandSavedMessageAlbums(replies, pool);
		}
		if (header->media() != nullptr) {
			return expandSavedMessageAlbums({ header }, pool);
		}
		return std::vector<not_null<HistoryItem*>>();
	};

	const auto addEntry = [&](
			const QString &name,
			not_null<HistoryItem*> anchor,
			const std::vector<not_null<HistoryItem*>> &payload,
			bool isTagStyle,
			const QString &overridePreview = QString()) {
		if (payload.empty()) {
			return;
		}
		SavedQuickReply entry;
		entry.name = name;
		entry.headerId = anchor->id;
		entry.messageCount = int(payload.size());
		entry.isTagStyle = isTagStyle;

		std::unordered_set<MsgId> seenMsgIds;
		if (seenMsgIds.insert(anchor->id).second) {
			entry.allMessageIds.push_back(anchor->id);
		}
		for (const auto item : payload) {
			if (seenMsgIds.insert(item->id).second) {
				entry.allMessageIds.push_back(item->id);
			}
			if (item->media() != nullptr) {
				entry.isMedia = true;
			}
			const auto itemText = item->originalText().text.trimmed();
			if (!isTagStyle && !entry.primaryTextId
				&& item->media() == nullptr
				&& !itemText.isEmpty()) {
				entry.primaryTextId = item->id;
			}
			if (entry.previewText.isEmpty() && !itemText.isEmpty()) {
				entry.previewText = itemText;
			}
		}
		if (isTagStyle && anchor->media() == nullptr) {
			entry.primaryTextId = anchor->id;
		}
		if (!overridePreview.isEmpty()) {
			entry.previewText = overridePreview;
		}

		seenLowerNames.insert(name.toLower());
		result.push_back(std::move(entry));
	};

	// Pass 1: exact "/name" or "#name" headers (newest first).
	for (auto it = pool.rbegin(); it != pool.rend(); ++it) {
		const auto header = *it;
		const auto trimmed = header->originalText().text.trimmed();
		if (trimmed.size() < 2
			|| (!trimmed.startsWith(u'/') && !trimmed.startsWith(u'#'))) {
			continue;
		}
		const auto token = trimmed.mid(1);
		if (!isValidShortcutToken(token)) {
			continue;
		}
		if (seenLowerNames.count(token.toLower())) {
			continue;
		}
		const auto payload = collectRepliesForHeader(header);
		if (!payload.empty()) {
			addEntry(token, header, payload, false);
		}
	}

	// Pass 2: inline "#name" or "/name" tags on text/media messages (newest first).
	const QRegularExpression tagRe(u"(?:^|\\s)([#/])([^\\s]+)"_q);
	for (auto it = pool.rbegin(); it != pool.rend(); ++it) {
		const auto item = *it;
		const auto &rawText = item->originalText().text;
		if (rawText.isEmpty()) {
			continue;
		}
		auto matches = tagRe.globalMatch(rawText);
		while (matches.hasNext()) {
			const auto m = matches.next();
			auto token = m.captured(2);
			while (!token.isEmpty()
				&& QString(u".,!?;:)]}\"'"_q).contains(token.back())) {
				token.chop(1);
			}
			if (!isValidShortcutToken(token)) {
				continue;
			}
			if (seenLowerNames.count(token.toLower())) {
				continue;
			}
			if (item->media() == nullptr && isExactShortcutHeader(item, token)) {
				continue;
			}
			const auto payload = expandSavedMessageAlbums({ item }, pool);
			auto preview = rawText;
			preview.remove(m.capturedStart(1), m.capturedEnd(2) - m.capturedStart(1));
			preview = preview.trimmed();
			if (preview.isEmpty()) {
				preview = rawText.trimmed();
			}
			addEntry(token, item, payload, true, preview);
			break;
		}
	}

	return result;
}

[[nodiscard]] bool savedReplyListDiffers(
		const std::vector<SavedQuickReply> &a,
		const std::vector<SavedQuickReply> &b) {
	if (a.size() != b.size()) {
		return true;
	}
	for (size_t i = 0; i < a.size(); ++i) {
		if (a[i].name != b[i].name
			|| a[i].headerId != b[i].headerId
			|| a[i].previewText != b[i].previewText
			|| a[i].messageCount != b[i].messageCount) {
			return true;
		}
	}
	return false;
}

std::vector<SavedQuickReply> updateSavedQuickReplyCacheFromPool(
		not_null<Main::Session*> session,
		const std::vector<not_null<HistoryItem*>> &pool,
		bool forceNotify = false) {
	auto list = scanSavedQuickReplies(pool);
	const auto sid = session->uniqueId();
	auto &cached = _savedQuickReplyCache[sid];
	const auto changed = forceNotify || savedReplyListDiffers(cached, list);
	cached = list;
	if (changed) {
		notifySavedQuickRepliesChanged(sid);
	}
	return list;
}

[[nodiscard]] QStringList configuredAutoReplyShortcutNames(
		not_null<Main::Session*> session) {
	const auto cfg = AyuSettings::getAutoReplyConfigForSession(session->uniqueId());
	QStringList result;
	const auto addUnique = [&](const QString &raw) {
		const auto normalized = normalizedShortcutName(raw);
		if (!isValidShortcutToken(normalized)) {
			return;
		}
		for (const auto &existing : result) {
			if (!QString::compare(existing, normalized, Qt::CaseInsensitive)) {
				return;
			}
		}
		result.push_back(normalized);
	};
	for (const auto &name : configuredShortcutNames(cfg.message, cfg.messages)) {
		addUnique(name);
	}
	for (const auto &rule : parseAutoReplyRules(cfg.rules)) {
		addUnique(rule.shortcutName);
	}
	addUnique(cfg.firstMessage);
	addUnique(cfg.noReplyShortcut);
	return result;
}

[[nodiscard]] MsgId extractSentMsgId(const MTPUpdates &updates) {
	MsgId found = 0;
	updates.match([&](const MTPDupdateShortSentMessage &d) {
		found = MsgId(d.vid().v);
	}, [&](const MTPDupdateShort &d) {
		d.vupdate().match([&](const MTPDupdateMessageID &id) {
			found = MsgId(id.vid().v);
		}, [&](const MTPDupdateNewMessage &m) {
			m.vmessage().match([&](const auto &msg) {
				found = MsgId(msg.vid().v);
			});
		}, [](const auto &) {});
	}, [&](const MTPDupdates &d) {
		for (const auto &u : d.vupdates().v) {
			u.match([&](const MTPDupdateMessageID &id) {
				if (!found) found = MsgId(id.vid().v);
			}, [&](const MTPDupdateNewMessage &m) {
				m.vmessage().match([&](const auto &msg) {
					if (!found) found = MsgId(msg.vid().v);
				});
			}, [](const auto &) {});
		}
	}, [&](const MTPDupdatesCombined &d) {
		for (const auto &u : d.vupdates().v) {
			u.match([&](const MTPDupdateMessageID &id) {
				if (!found) found = MsgId(id.vid().v);
			}, [&](const MTPDupdateNewMessage &m) {
				m.vmessage().match([&](const auto &msg) {
					if (!found) found = MsgId(msg.vid().v);
				});
			}, [](const auto &) {});
		}
	}, [](const auto &) {});
	return found;
}

// ── Quick Reply (ShortcutMessages) non-Premium replay ─────────────────────

struct QuickReplyMessageData {
	MsgId id = 0;
	uint64 groupedId = 0;
	bool invertMedia = false;
	TextWithEntities text;
	PhotoData *photo = nullptr;
	DocumentData *document = nullptr;
	bool hasSpoiler = false;
};

[[nodiscard]] TextWithTags toTextWithTags(const TextWithEntities &text) {
	return TextWithTags{
		text.text,
		TextUtilities::ConvertEntitiesToTextTags(text.entities),
	};
}

void sendFromShortcutMessages(
		not_null<Main::Session*> session,
		not_null<History*> history,
		BusinessShortcutId shortcutId,
		bool requireAutoReplyActive,
		Fn<void(bool)> done) {
	const auto isAllowed = [=] {
		return !requireAutoReplyActive
			|| AyuSettings::isAutoReplyActiveForSession(session->uniqueId());
	};
	if (!isAllowed() || !shortcutId) {
		done(false);
		return;
	}

	session->api().request(MTPmessages_GetQuickReplyMessages(
		MTP_flags(0),
		MTP_int(shortcutId),
		MTPVector<MTPint>(),
		MTP_long(0)
	)).done([=](const MTPmessages_Messages &result) {
		if (!isAllowed()) {
			done(false);
			return;
		}

		std::vector<QuickReplyMessageData> entries;
		result.match([](const MTPDmessages_messagesNotModified &) {
		}, [&](const auto &data) {
			session->data().processUsers(data.vusers());
			session->data().processChats(data.vchats());

			for (const auto &tlMsg : data.vmessages().v) {
				tlMsg.match([&](const MTPDmessage &d) {
					QuickReplyMessageData entry;
					entry.id = MsgId(d.vid().v);
					entry.groupedId = d.vgrouped_id().value_or_empty();
					entry.invertMedia = d.is_invert_media();
					entry.text = TextWithEntities{
						qs(d.vmessage()),
						Api::EntitiesFromMTP(
							session,
							d.ventities().value_or_empty()),
					};
					if (const auto media = d.vmedia()) {
						media->match([&](const MTPDmessageMediaPhoto &p) {
							if (const auto photo = p.vphoto()) {
								photo->match([&](const MTPDphoto &ph) {
									entry.photo = session->data().processPhoto(ph);
								}, [](const MTPDphotoEmpty &) {
								});
								entry.hasSpoiler = p.is_spoiler();
							}
						}, [&](const MTPDmessageMediaDocument &dm) {
							if (const auto doc = dm.vdocument()) {
								doc->match([&](const MTPDdocument &dData) {
									entry.document = session->data().processDocument(
										dData,
										dm.valt_documents());
								}, [](const MTPDdocumentEmpty &) {
								});
								entry.hasSpoiler = dm.is_spoiler();
							}
						}, [](const auto &) {
						});
					}
					if (entry.photo
						|| entry.document
						|| !entry.text.text.trimmed().isEmpty()) {
						entries.push_back(std::move(entry));
					}
				}, [](const auto &) {
				});
			}
		});

		if (entries.empty()) {
			done(false);
			return;
		}

		std::sort(
			entries.begin(),
			entries.end(),
			[](const QuickReplyMessageData &a, const QuickReplyMessageData &b) {
				return a.id < b.id;
			});

		for (size_t i = 0; i < entries.size(); ++i) {
			const auto &e = entries[i];

			// Group consecutive album items (same non-zero groupedId) into SendMultiMedia.
			if (e.groupedId && (e.photo || e.document)) {
				size_t endIdx = i + 1;
				while (endIdx < entries.size()
					&& (endIdx - i) < 10
					&& entries[endIdx].groupedId == e.groupedId
					&& (entries[endIdx].photo || entries[endIdx].document)) {
					++endIdx;
				}
				if ((endIdx - i) >= 2) {
					QVector<MTPInputSingleMedia> medias;
					medias.reserve(int(endIdx - i));
					for (size_t k = i; k < endIdx; ++k) {
						const auto &item = entries[k];
						MTPInputMedia inputMedia;
						if (item.photo) {
							using PFlag = MTPDinputMediaPhoto::Flag;
							inputMedia = MTP_inputMediaPhoto(
								MTP_flags(item.hasSpoiler
									? PFlag::f_spoiler
									: PFlag(0)),
								item.photo->mtpInput(),
								MTPint());
						} else {
							using DFlag = MTPDinputMediaDocument::Flag;
							inputMedia = MTP_inputMediaDocument(
								MTP_flags(item.hasSpoiler
									? DFlag::f_spoiler
									: DFlag(0)),
								item.document->mtpInput(),
								MTPInputPhoto(),
								MTPint(),
								MTPint(),
								MTPstring());
						}

						auto caption = item.text;
						TextUtilities::Trim(caption);
						if (!session->user()->isPremium()) {
							caption.entities.erase(
								std::remove_if(
									caption.entities.begin(),
									caption.entities.end(),
									[](const EntityInText &ent) {
										return ent.type() == EntityType::CustomEmoji;
									}),
								caption.entities.end());
						}
						auto sentEntities = Api::EntitiesToMTP(
							session,
							caption.entities,
							Api::ConvertOption::SkipLocal);
						const auto singleFlags = !sentEntities.v.isEmpty()
							? MTPDinputSingleMedia::Flag::f_entities
							: MTPDinputSingleMedia::Flag(0);
						medias.push_back(MTP_inputSingleMedia(
							MTP_flags(singleFlags),
							inputMedia,
							MTP_long(base::RandomValue<uint64>()),
							MTP_string(caption.text),
							sentEntities));
					}

					using MFlag = MTPmessages_SendMultiMedia::Flag;
					const auto flags = MFlag(0)
						| (e.invertMedia ? MFlag::f_invert_media : MFlag(0));
					history->sendRequestId = session->api().request(
						MTPmessages_SendMultiMedia(
							MTP_flags(flags),
							history->peer->input(),
							MTPInputReplyTo(),
							MTP_vector<MTPInputSingleMedia>(medias),
							MTP_int(0),
							MTP_inputPeerEmpty(),
							MTPInputQuickReplyShortcut(),
							MTP_long(0),
							MTP_long(0))
					).done([=](const MTPUpdates &updatesResult) {
						session->api().applyUpdates(updatesResult);
					}).afterRequest(
						history->sendRequestId
					).send();

					i = endIdx - 1;
					continue;
				}
			}

			Api::MessageToSend msg(Api::SendAction{ history });
			msg.action.clearDraft = false;
			msg.action.options.invertCaption = e.invertMedia;
			msg.textWithTags = toTextWithTags(e.text);

			if (e.photo) {
				Api::SendExistingPhoto(std::move(msg), e.photo);
			} else if (e.document) {
				Api::SendExistingDocument(std::move(msg), e.document);
			} else {
				session->api().sendMessage(std::move(msg));
			}
		}

		done(true);
	}).fail([=](const MTP::Error &) {
		done(false);
	}).send();
}

void sendReplyImpl(
		not_null<Main::Session*> session,
		not_null<History*> history,
		QStringList configuredValues,
		bool requireAutoReplyActive,
		Fn<void(bool)> done) {
	const auto kRetryDelayMs = 700;
	const auto kMaxRetries = 12;

	auto trySendAndFinish = std::make_shared<std::function<void(int)>>();
	*trySendAndFinish = [=](int retriesLeft) {
		if (requireAutoReplyActive
			&& !AyuSettings::isAutoReplyActiveForSession(session->uniqueId())) {
			done(false);
			return;
		}

		if (configuredValues.empty()) {
			done(false);
			return;
		}

		auto shortcutCandidates = QStringList();
		shortcutCandidates.reserve(configuredValues.size());
		for (const auto &value : configuredValues) {
			const auto normalized = normalizedShortcutName(value);
			if (!normalized.isEmpty()) {
				shortcutCandidates.push_back(normalized);
			}
		}
		if (shortcutCandidates.empty()) {
			done(false);
			return;
		}

		static std::mt19937 rng(std::random_device{}());
		const auto shortcutOffset = !shortcutCandidates.empty()
			? std::uniform_int_distribution<int>(0, shortcutCandidates.size() - 1)(rng)
			: 0;

		auto &shortcuts = session->data().shortcutMessages();
		shortcuts.preloadShortcuts();

		for (int i = 0; i != shortcutCandidates.size(); ++i) {
			const auto &name = shortcutCandidates[(shortcutOffset + i) % shortcutCandidates.size()];
			const auto shortcutId = shortcuts.lookupShortcutId(name);
			if (shortcutId) {
				const auto fallbackToShortcutOrSaved = [=] {
					sendFromShortcutMessages(
						session,
						history,
						shortcutId,
						requireAutoReplyActive,
						[=](bool ok) {
							if (ok) {
								done(true);
							} else {
								sendFromSavedMessages(
									session,
									history,
									shortcutCandidates,
									shortcutOffset,
									requireAutoReplyActive,
									done);
							}
						});
				};

				if (session->user()->isPremium()) {
					session->api().request(MTPmessages_SendQuickReplyMessages(
						history->peer->input(),
						MTP_int(shortcutId),
						MTP_vector<MTPint>(),
						MTP_vector<MTPlong>()
					)).done([=](const MTPUpdates &result) {
						session->api().applyUpdates(result);
						done(true);
					}).fail([=](const MTP::Error &) {
						fallbackToShortcutOrSaved();
					}).send();
				} else {
					fallbackToShortcutOrSaved();
				}
				return;
			}
		}

		if (!shortcuts.shortcutsLoaded() && retriesLeft > 0) {
			dispatchToMainThread([=] {
				(*trySendAndFinish)(retriesLeft - 1);
			}, kRetryDelayMs);
		} else {
			sendFromSavedMessages(
				session,
				history,
				shortcutCandidates,
				shortcutOffset,
				requireAutoReplyActive,
				done);
		}
	};

	(*trySendAndFinish)(kMaxRetries);
}

void sendReply(
		not_null<Main::Session*> session,
		not_null<History*> history,
		QStringList configuredValues,
		Fn<void(bool)> done) {
	sendReplyImpl(
		session,
		history,
		std::move(configuredValues),
		true,
		std::move(done));
}

void scheduleReply(
		not_null<Main::Session*> session,
		not_null<History*> history,
		QStringList configuredValues,
		SessionId sessionId,
		PeerId peerId,
		bool simulateTyping,
		int typingDelayMs,
		int sendingDelayMs) {
	if (simulateTyping && typingDelayMs > 0) {
		// Start typing indicator immediately, then send after typingDelay + sendingDelay.
		dispatchToMainThread([session, history, configuredValues, sessionId, peerId, typingDelayMs, sendingDelayMs]() {
			if (!AyuSettings::isAutoReplyActiveForSession(session->uniqueId())) {
				clearPendingReply(sessionId, peerId);
				return;
			}
			session->sendProgressManager().update(
				history,
				Api::SendProgressType::Typing);

			// Schedule actual send after typing delay has elapsed.
			dispatchToMainThread([session, history, configuredValues, sessionId, peerId, sendingDelayMs]() {
				if (!AyuSettings::isAutoReplyActiveForSession(session->uniqueId())) {
					clearPendingReply(sessionId, peerId);
					return;
				}
				session->sendProgressManager().cancelTyping(history);

				if (sendingDelayMs > 0) {
					dispatchToMainThread([session, history, configuredValues, sessionId, peerId]() {
						if (!AyuSettings::isAutoReplyActiveForSession(session->uniqueId())) {
							clearPendingReply(sessionId, peerId);
							return;
						}
						sendReply(session, history, configuredValues, [=](bool) {
							clearPendingReply(sessionId, peerId);
						});
					}, sendingDelayMs);
				} else {
					sendReply(session, history, configuredValues, [=](bool) {
						clearPendingReply(sessionId, peerId);
					});
				}
			}, typingDelayMs);
		});
	} else if (sendingDelayMs > 0) {
		dispatchToMainThread([session, history, configuredValues, sessionId, peerId]() {
			if (!AyuSettings::isAutoReplyActiveForSession(session->uniqueId())) {
				clearPendingReply(sessionId, peerId);
				return;
			}
			sendReply(session, history, configuredValues, [=](bool) {
				clearPendingReply(sessionId, peerId);
			});
		}, sendingDelayMs);
	} else {
		dispatchToMainThread([session, history, configuredValues, sessionId, peerId]() {
			if (!AyuSettings::isAutoReplyActiveForSession(session->uniqueId())) {
				clearPendingReply(sessionId, peerId);
				return;
			}
			sendReply(session, history, configuredValues, [=](bool) {
				clearPendingReply(sessionId, peerId);
			});
		});
	}
}

// ── No-Reply Timeout helpers ──────────────────────────────────────────────

void cancelNoReplyTimeout(SessionId sessionId, PeerId peerId) {
	// Remove the outgoing timestamp so the pending timer (if any) becomes a no-op.
	auto oit = _lastOutgoingTime.find(sessionId);
	if (oit != end(_lastOutgoingTime)) {
		oit->second.erase(peerId);
		if (oit->second.empty()) {
			_lastOutgoingTime.erase(oit);
		}
	}
	auto pit = _noReplyPending.find(sessionId);
	if (pit != end(_noReplyPending)) {
		pit->second.erase(peerId);
		if (pit->second.empty()) {
			_noReplyPending.erase(pit);
		}
	}
}

[[nodiscard]] bool isNoReplyFired(SessionId sessionId, PeerId peerId) {
	const auto i = _noReplyFired.find(sessionId);
	if (i == end(_noReplyFired)) {
		return false;
	}
	return i->second.count(peerId) > 0;
}

void markNoReplyFired(SessionId sessionId, PeerId peerId) {
	_noReplyFired[sessionId].insert(peerId);
	saveState();
}

void scheduleNoReplyTimeout(
		not_null<Main::Session*> session,
		not_null<History*> history,
		SessionId sessionId,
		PeerId peerId,
		qint64 outgoingTimestamp,
		int timeoutMs) {
	// Mark that we have a pending check for this peer.
	_noReplyPending[sessionId].insert(peerId);

	dispatchToMainThread([session, history, sessionId, peerId, outgoingTimestamp]() {
		const auto config = AyuSettings::getAutoReplyConfigForSession(session->uniqueId());
		// Check that auto-reply and no-reply follow-up are still active for this session.
		if (!config.enabled || !config.noReplyEnabled) {
			cancelNoReplyTimeout(sessionId, peerId);
			return;
		}

		// Check if the timer is still relevant: the outgoing timestamp must match
		// (i.e. no newer outgoing message was sent, and no incoming reply arrived).
		const auto oit = _lastOutgoingTime.find(sessionId);
		if (oit == end(_lastOutgoingTime)) {
			cancelNoReplyTimeout(sessionId, peerId);
			return;
		}
		const auto pit = oit->second.find(peerId);
		if (pit == end(oit->second) || pit->second != outgoingTimestamp) {
			// Timestamp changed → a newer message was sent or timer was cancelled.
			cancelNoReplyTimeout(sessionId, peerId);
			return;
		}

		// Check once-per-peer.
		if (config.noReplyOncePerPeer && isNoReplyFired(sessionId, peerId)) {
			cancelNoReplyTimeout(sessionId, peerId);
			return;
		}

		// Get the shortcut(s) to send.
		const auto shortcutCandidates = configuredShortcutNames(
			config.noReplyShortcut,
			QString());
		if (shortcutCandidates.empty()) {
			cancelNoReplyTimeout(sessionId, peerId);
			return;
		}

		// Send the follow-up reply using the same non-Premium / Saved Messages fallback pipeline.
		const bool simulateTyping = config.simulateTyping;
		const int typingDelayMs = simulateTyping ? config.typingDelayMs : 0;
		const int sendingDelayMs = config.sendingDelayMs;

		markNoReplyFired(sessionId, peerId);
		cancelNoReplyTimeout(sessionId, peerId);

		scheduleReply(
			session,
			history,
			shortcutCandidates,
			sessionId,
			peerId,
			simulateTyping,
			typingDelayMs,
			sendingDelayMs);
	}, timeoutMs);
}

void processOutgoingItem(not_null<HistoryItem*> item) {
	// Only handle outgoing, non-service messages.
	if (!item->out() || item->isService()) {
		return;
	}

	const auto history = item->history();
	const auto peer = history->peer;

	// Only for private user chats.
	if (!peer->isUser() || peer->isSelf()) {
		return;
	}
	if (const auto user = peer->asUser()) {
		if (user->isBot()) {
			return;
		}
	}

	const auto session = &history->session();
	const auto sessionId = session->uniqueId();
	const auto config = AyuSettings::getAutoReplyConfigForSession(sessionId);
	if (!config.enabled || !config.noReplyEnabled) {
		return;
	}

	const auto peerId = peer->id.value;

	// Check once-per-peer.
	if (config.noReplyOncePerPeer && isNoReplyFired(sessionId, peerId)) {
		return;
	}

	const auto shortcutCandidates = configuredShortcutNames(
		config.noReplyShortcut,
		QString());
	if (shortcutCandidates.empty()) {
		return;
	}

	// Record outgoing timestamp and schedule timeout.
	const auto now = QDateTime::currentMSecsSinceEpoch();
	_lastOutgoingTime[sessionId][peerId] = now;

	const int timeoutMs = config.noReplyTimeoutMinutes * 60 * 1000;

	scheduleNoReplyTimeout(
		session,
		history,
		sessionId,
		peerId,
		now,
		timeoutMs);
}

void processItem(not_null<HistoryItem*> item) {
	// Only handle incoming, non-outgoing, regular (not service) messages.
	if (item->out() || item->isService()) {
		return;
	}

	// ── Cancel any pending no-reply timeout for this peer ─────────────────
	{
		const auto history = item->history();
		const auto peer = history->peer;
		if (peer->isUser() && !peer->isSelf()) {
			const auto session = &history->session();
			const auto sessionId = session->uniqueId();
			const auto peerId = peer->id.value;
			cancelNoReplyTimeout(sessionId, peerId);
		}
	}

	const auto history = item->history();
	const auto peer = history->peer;

	// Never reply to channels or broadcast-type chats where we can't DM back.
	// Only reply to private chats (user).
	if (!peer->isUser()) {
		return;
	}

	// Don't reply to ourselves (Saved Messages).
	if (peer->isSelf()) {
		return;
	}

	// Don't reply to bots.
	if (const auto user = peer->asUser()) {
		if (user->isBot()) {
			return;
		}
	}

	const auto session = &history->session();
	const auto sessionId = session->uniqueId();
	const auto config = AyuSettings::getAutoReplyConfigForSession(sessionId);
	if (!config.enabled) {
		return;
	}
	const auto peerId = peer->id.value;

	// If peer has been stopped (sent an image), don't auto-reply anymore.
	if (isPeerStopped(sessionId, peerId)) {
		return;
	}

	// If message contains an image/photo, stop auto-replying to this peer.
	if (hasAnyImageMedia(item)) {
		(void)markStoppedPeer(sessionId, peerId);
		return;
	}

	const auto configuredShortcuts = configuredShortcutNames(
		config.message,
		config.messages);

	// ── First-message quick reply ────────────────────────────────────────────
	// If enabled and this is the first message we've ever seen from this peer
	// this session, check for trigger-word rules first, then fall back to
	// the first-message shortcut (or global shortcuts if unset).
	if (config.firstMessageEnabled) {
		auto &firstSent = _firstMessageSent[sessionId];
		if (!firstSent.count(peerId)) {
			const auto &rulesRaw = config.rules;
			QStringList firstCandidates;
			const auto text = item->originalText().text;

			// If trigger-word blacklist is enabled and the first message contains
			// any trigger word, skip the first-message auto-reply entirely.
			if (config.triggerWordsOnly && !config.triggerWords.trimmed().isEmpty()) {
				if (matchesTriggerWords(text, config.triggerWords)) {
					return;
				}
			}

			// Check if this first message matches any trigger-word rule.
			if (!rulesRaw.trimmed().isEmpty()) {
				const auto rules = parseAutoReplyRules(rulesRaw);
				const auto lower = text.toLower();
				QString matchedTrigger;
				for (const auto &rule : rules) {
					if (lower.contains(rule.triggerWord)) {
						matchedTrigger = rule.triggerWord;
						firstCandidates = configuredShortcutNames(rule.shortcutName, QString());
						break;
					}
				}
				if (!matchedTrigger.isEmpty()) {
					// Each trigger word fires at most once per peer.
					(void)markUsedTrigger(sessionId, peerId, matchedTrigger);
				}
			}

			// Fall back to first-message shortcut(s) or global shortcuts if no trigger matched.
			if (firstCandidates.empty()) {
				auto explicitFirst = configuredShortcutNames(config.firstMessage, QString());
				firstCandidates = explicitFirst.empty()
					? configuredShortcuts
					: std::move(explicitFirst);
			}

			if (!firstCandidates.empty() && markPendingReply(sessionId, peerId)) {
				firstSent.insert(peerId);
				saveState();
				const auto simulateTyping = config.simulateTyping;
				const auto typingDelayMs = simulateTyping ? config.typingDelayMs : 0;
				const auto sendingDelayMs = config.sendingDelayMs;
				scheduleReply(
					session,
					history,
					firstCandidates,
					sessionId,
					peerId,
					simulateTyping,
					typingDelayMs,
					sendingDelayMs);
				return;
			}
		}
	}

	// ── Normal auto-reply ────────────────────────────────────────────────────
	// Only use per-trigger-word rules ("word=shortcut" lines).
	// If no rule matches, don't reply.

	const auto &rulesRaw = config.rules;
	if (rulesRaw.trimmed().isEmpty()) {
		// No rules configured -> don't reply
		return;
	}

	const auto rules = parseAutoReplyRules(rulesRaw);
	const auto text = item->originalText().text;

	// If trigger-word blacklist is enabled and message contains any trigger word,
	// skip the auto-reply for this message.
	if (config.triggerWordsOnly && !config.triggerWords.trimmed().isEmpty()) {
		if (matchesTriggerWords(text, config.triggerWords)) {
			return;
		}
	}

	const auto lower = text.toLower();
	QString matchedTrigger;
	QStringList shortcutsToSend;
	for (const auto &rule : rules) {
		if (lower.contains(rule.triggerWord)) {
			matchedTrigger = rule.triggerWord;
			shortcutsToSend = configuredShortcutNames(rule.shortcutName, QString());
			break;
		}
	}

	if (shortcutsToSend.empty()) {
		// No rule matched -> don't reply
		return;
	}

	// Each trigger word fires at most once per peer per session.
	if (!markUsedTrigger(sessionId, peerId, matchedTrigger)) {
		return;
	}

	// De-duplicate only while a delayed reply is in-flight.
	if (!markPendingReply(sessionId, peerId)) {
		return;
	}

	// Schedule the work with delays on the main thread.
	const bool simulateTyping = config.simulateTyping;
	const int typingDelayMs = simulateTyping ? config.typingDelayMs : 0;
	const int sendingDelayMs = config.sendingDelayMs;

	scheduleReply(
		session,
		history,
		shortcutsToSend,
		sessionId,
		peerId,
		simulateTyping,
		typingDelayMs,
		sendingDelayMs);
}

// ── Persistence ────────────────────────────────────────────────────────────

[[nodiscard]] QString getTrackingDataPath() {
	return cWorkingDir() + u"tdata/ayu_autoreply_tracking.json"_q;
}

void saveState() {
	QJsonObject root;

	QJsonObject firstObj;
	for (const auto &[sessionId, peers] : _firstMessageSent) {
		QJsonArray arr;
		for (const auto &peerId : peers) {
			arr.append(QString::number(peerId));
		}
		firstObj[QString::number(sessionId)] = arr;
	}
	root[u"firstMessageSent"_q] = firstObj;

	QJsonObject stoppedObj;
	for (const auto &[sessionId, peers] : _stoppedPeers) {
		QJsonArray arr;
		for (const auto &peerId : peers) {
			arr.append(QString::number(peerId));
		}
		stoppedObj[QString::number(sessionId)] = arr;
	}
	root[u"stoppedPeers"_q] = stoppedObj;

	QJsonObject triggersObj;
	for (const auto &[sessionId, perPeer] : _usedTriggers) {
		QJsonObject peerObj;
		for (const auto &[peerId, triggers] : perPeer) {
			QJsonArray arr;
			for (const auto &trigger : triggers) {
				arr.append(trigger);
			}
			peerObj[QString::number(peerId)] = arr;
		}
		triggersObj[QString::number(sessionId)] = peerObj;
	}
	root[u"usedTriggers"_q] = triggersObj;

	QJsonObject noReplyObj;
	for (const auto &[sessionId, peers] : _noReplyFired) {
		QJsonArray arr;
		for (const auto &peerId : peers) {
			arr.append(QString::number(peerId));
		}
		noReplyObj[QString::number(sessionId)] = arr;
	}
	root[u"noReplyFired"_q] = noReplyObj;

	QFile file(getTrackingDataPath());
	if (file.open(QIODevice::WriteOnly)) {
		file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
	}
}

void loadState() {
	QFile file(getTrackingDataPath());
	if (!file.open(QIODevice::ReadOnly)) {
		return;
	}

	const auto doc = QJsonDocument::fromJson(file.readAll());
	if (doc.isNull() || !doc.isObject()) {
		return;
	}

	const auto root = doc.object();

	_firstMessageSent.clear();
	_stoppedPeers.clear();
	_usedTriggers.clear();
	_noReplyFired.clear();

	if (root.contains(u"firstMessageSent"_q)) {
		const auto obj = root[u"firstMessageSent"_q].toObject();
		for (auto it = obj.begin(); it != obj.end(); ++it) {
			const auto sessionId = it.key().toULongLong();
			const auto arr = it.value().toArray();
			std::unordered_set<PeerId> peers;
			for (const auto &val : arr) {
				peers.insert(val.toString().toULongLong());
			}
			_firstMessageSent[sessionId] = std::move(peers);
		}
	}

	if (root.contains(u"stoppedPeers"_q)) {
		const auto obj = root[u"stoppedPeers"_q].toObject();
		for (auto it = obj.begin(); it != obj.end(); ++it) {
			const auto sessionId = it.key().toULongLong();
			const auto arr = it.value().toArray();
			std::unordered_set<PeerId> peers;
			for (const auto &val : arr) {
				peers.insert(val.toString().toULongLong());
			}
			_stoppedPeers[sessionId] = std::move(peers);
		}
	}

	if (root.contains(u"usedTriggers"_q)) {
		const auto triggersObj = root[u"usedTriggers"_q].toObject();
		for (auto it = triggersObj.begin(); it != triggersObj.end(); ++it) {
			const auto sessionId = it.key().toULongLong();
			const auto peerObj = it.value().toObject();
			std::unordered_map<PeerId, std::unordered_set<QString>> perPeer;
			for (auto pit = peerObj.begin(); pit != peerObj.end(); ++pit) {
				const auto peerId = pit.key().toULongLong();
				const auto arr = pit.value().toArray();
				std::unordered_set<QString> triggers;
				for (const auto &val : arr) {
					triggers.insert(val.toString());
				}
				perPeer[peerId] = std::move(triggers);
			}
			_usedTriggers[sessionId] = std::move(perPeer);
		}
	}

	if (root.contains(u"noReplyFired"_q)) {
		const auto obj = root[u"noReplyFired"_q].toObject();
		for (auto it = obj.begin(); it != obj.end(); ++it) {
			const auto sessionId = it.key().toULongLong();
			const auto arr = it.value().toArray();
			std::unordered_set<PeerId> peers;
			for (const auto &val : arr) {
				peers.insert(val.toString().toULongLong());
			}
			_noReplyFired[sessionId] = std::move(peers);
		}
	}
}

void resetPeerTracking(SessionId sessionId, PeerId peerId) {
	auto changed = false;

	auto it = _firstMessageSent.find(sessionId);
	if (it != end(_firstMessageSent)) {
		changed |= (it->second.erase(peerId) > 0);
		if (it->second.empty()) {
			_firstMessageSent.erase(it);
		}
	}

	auto sit = _stoppedPeers.find(sessionId);
	if (sit != end(_stoppedPeers)) {
		changed |= (sit->second.erase(peerId) > 0);
		if (sit->second.empty()) {
			_stoppedPeers.erase(sit);
		}
	}

	auto tit = _usedTriggers.find(sessionId);
	if (tit != end(_usedTriggers)) {
		auto pit = tit->second.find(peerId);
		if (pit != end(tit->second)) {
			tit->second.erase(pit);
			changed = true;
			if (tit->second.empty()) {
				_usedTriggers.erase(tit);
			}
		}
	}

	auto nit = _noReplyFired.find(sessionId);
	if (nit != end(_noReplyFired)) {
		changed |= (nit->second.erase(peerId) > 0);
		if (nit->second.empty()) {
			_noReplyFired.erase(nit);
		}
	}

	cancelNoReplyTimeout(sessionId, peerId);

	if (changed) {
		saveState();
	}
}

} // namespace

void sendQuickReply(
		not_null<Main::Session*> session,
		not_null<History*> history,
		const QString &shortcutName,
		Fn<void(bool)> done) {
	const auto normalized = normalizedShortcutName(shortcutName);
	if (normalized.isEmpty()) {
		if (done) {
			done(false);
		}
		return;
	}
	sendReplyImpl(
		session,
		history,
		QStringList{ normalized },
		false,
		[done = std::move(done)](bool ok) {
			if (done) {
				done(ok);
			}
		});
}

QStringList knownSavedShortcutNames(not_null<Main::Session*> session) {
	QStringList result;
	const auto addUnique = [&](const QString &name) {
		if (name.isEmpty()) {
			return;
		}
		for (const auto &existing : result) {
			if (!QString::compare(existing, name, Qt::CaseInsensitive)) {
				return;
			}
		}
		result.push_back(name);
	};

	const auto sid = session->uniqueId();
	const auto cachedIt = _savedQuickReplyCache.find(sid);
	if (cachedIt != end(_savedQuickReplyCache)) {
		for (const auto &entry : cachedIt->second) {
			addUnique(entry.name);
		}
	} else {
		const auto scanned = scanSavedQuickReplies(
			collectLoadedSavedMessages(session, {}));
		for (const auto &entry : scanned) {
			addUnique(entry.name);
		}
	}

	for (const auto &configured : configuredAutoReplyShortcutNames(session)) {
		addUnique(configured);
	}
	return result;
}

bool hasKnownQuickReply(
		not_null<Main::Session*> session,
		const QString &name) {
	const auto normalized = normalizedShortcutName(name);
	if (normalized.isEmpty()) {
		return false;
	}
	if (session->data().shortcutMessages().lookupShortcutId(normalized)) {
		return true;
	}
	for (const auto &known : knownSavedShortcutNames(session)) {
		if (!QString::compare(known, normalized, Qt::CaseInsensitive)) {
			return true;
		}
	}
	const auto pool = collectLoadedSavedMessages(session, {});
	return !findSavedMessagesForShortcut(pool, normalized).empty();
}

rpl::producer<> savedQuickRepliesChanged(not_null<Main::Session*> session) {
	const auto sid = session->uniqueId();
	auto &stream = _savedQuickRepliesChanged[sid];
	if (!stream) {
		stream = std::make_shared<rpl::event_stream<>>();
	}
	return stream->events();
}

void loadSavedQuickReplies(
		not_null<Main::Session*> session,
		Fn<void(std::vector<SavedQuickReply>)> done) {
	const auto self = session->user();
	const auto knownIds = std::make_shared<std::unordered_set<MsgId>>();
	session->api().request(MTPmessages_GetHistory(
		self->input(),
		MTP_int(0),
		MTP_int(0),
		MTP_int(0),
		MTP_int(100),
		MTP_int(0),
		MTP_int(0),
		MTP_long(0)
	)).done([=](const MTPmessages_Messages &result) {
		session->data().processExistingMessages(nullptr, result);
		recordMessageIds(result, knownIds);
		auto list = updateSavedQuickReplyCacheFromPool(
			session,
			collectLoadedSavedMessages(session, *knownIds));
		if (done) {
			done(std::move(list));
		}
	}).fail([=](const MTP::Error &) {
		auto list = updateSavedQuickReplyCacheFromPool(
			session,
			collectLoadedSavedMessages(session, *knownIds));
		if (done) {
			done(std::move(list));
		}
	}).send();
}

void sendMediaRepliesToHeader(
		not_null<Main::Session*> session,
		MsgId headerMsgId,
		const QString &captionText,
		const QStringList &mediaPaths) {
	if (!headerMsgId || mediaPaths.isEmpty()) {
		return;
	}
	const auto selfPeerId = session->userPeerId();
	const auto selfHistory = session->data().history(selfPeerId);
	const auto premium = session->user()->isPremium();
	const auto maxBatch = std::max(1, Ui::MaxAlbumItems());

	Api::SendAction action(selfHistory);
	action.clearDraft = false;
	action.replyTo = FullReplyTo{
		.messageId = FullMsgId(selfPeerId, headerMsgId),
	};

	auto caption = TextWithTags{ captionText, {} };
	for (int offset = 0; offset < mediaPaths.size(); offset += maxBatch) {
		const auto chunk = mediaPaths.mid(offset, maxBatch);
		auto list = Storage::PrepareMediaList(
			chunk,
			st::sendMediaPreviewSize,
			premium);
		if (list.error != Ui::PreparedList::Error::None
			|| list.files.empty()) {
			continue;
		}
		auto way = Ui::SendFilesWay();
		way.setGroupFiles(true);
		way.setSendImagesAsPhotos(true);
		auto groups = Ui::DivideByGroups(std::move(list), way, false);
		if ((groups.size() != 1 || !groups.front().sentWithCaption())
			&& !caption.text.isEmpty()) {
			auto msg = Api::MessageToSend(action);
			msg.textWithTags = base::take(caption);
			session->api().sendMessage(std::move(msg));
		}
		for (auto &group : groups) {
			const auto album = (group.type != Ui::AlbumType::None)
				? std::make_shared<SendingAlbum>()
				: nullptr;
			session->api().sendFiles(
				std::move(group.list),
				SendMediaType::Photo,
				base::take(caption),
				album,
				action);
		}
	}
}

void saveSavedQuickReply(
		not_null<Main::Session*> session,
		const QString &originalName,
		const QString &newName,
		const QString &text,
		const QStringList &mediaPaths,
		Fn<void(bool ok, MsgId headerId, QString error)> done) {
	const auto finish = [done](bool ok, MsgId headerId, const QString &error) {
		if (done) {
			done(ok, headerId, error);
		}
	};
	const auto cleanOrig = normalizedShortcutName(originalName);
	const auto cleanNew = normalizedShortcutName(newName);
	const auto trimmedText = text.trimmed();
	const auto hasMedia = !mediaPaths.isEmpty();
	if (!isValidShortcutToken(cleanNew)) {
		finish(false, 0, u"Invalid shortcut name"_q);
		return;
	}

	const auto self = session->user();
	const auto addOptimisticCacheEntry = [=](MsgId headerMsgId) {
		auto &cached = _savedQuickReplyCache[session->uniqueId()];
		for (const auto &entry : cached) {
			if (!QString::compare(entry.name, cleanNew, Qt::CaseInsensitive)) {
				return;
			}
		}
		SavedQuickReply entry;
		entry.name = cleanNew;
		entry.headerId = headerMsgId;
		entry.previewText = trimmedText;
		entry.messageCount = std::max(1, int(mediaPaths.size()));
		entry.isMedia = hasMedia;
		entry.allMessageIds.push_back(headerMsgId);
		cached.push_back(std::move(entry));
	};

	const auto createNew = [=] {
		if (trimmedText.isEmpty() && !hasMedia) {
			finish(false, 0, u"Message cannot be empty"_q);
			return;
		}
		session->api().request(MTPmessages_SendMessage(
			MTP_flags(MTPmessages_SendMessage::Flags(0)),
			self->input(),
			MTPInputReplyTo(),
			MTP_string(u"/"_q + cleanNew),
			MTP_long(base::RandomValue<uint64>()),
			MTPReplyMarkup(),
			MTPVector<MTPMessageEntity>(),
			MTP_int(0),
			MTP_int(0),
			MTP_inputPeerEmpty(),
			MTPInputQuickReplyShortcut(),
			MTP_long(0),
			MTP_long(0),
			MTPSuggestedPost()
		)).done([=](const MTPUpdates &updates) {
			session->api().applyUpdates(updates);
			const auto headerMsgId = extractSentMsgId(updates);
			if (!headerMsgId) {
				finish(false, 0, u"Failed to create shortcut header"_q);
				return;
			}
			if (hasMedia) {
				sendMediaRepliesToHeader(
					session,
					headerMsgId,
					trimmedText,
					mediaPaths);
				addOptimisticCacheEntry(headerMsgId);
				notifySavedQuickRepliesChanged(session->uniqueId());
				finish(true, headerMsgId, QString());
				return;
			}
			const auto replyTo = MTP_inputReplyToMessage(
				MTP_flags(0),
				MTP_int(headerMsgId.bare),
				MTPint(),
				MTPInputPeer(),
				MTPstring(),
				MTPVector<MTPMessageEntity>(),
				MTPint(),
				MTPInputPeer(),
				MTPint());
			session->api().request(MTPmessages_SendMessage(
				MTP_flags(MTPmessages_SendMessage::Flag::f_reply_to),
				self->input(),
				replyTo,
				MTP_string(trimmedText),
				MTP_long(base::RandomValue<uint64>()),
				MTPReplyMarkup(),
				MTPVector<MTPMessageEntity>(),
				MTP_int(0),
				MTP_int(0),
				MTP_inputPeerEmpty(),
				MTPInputQuickReplyShortcut(),
				MTP_long(0),
				MTP_long(0),
				MTPSuggestedPost()
			)).done([=](const MTPUpdates &replyUpdates) {
				session->api().applyUpdates(replyUpdates);
				loadSavedQuickReplies(
					session,
					[=](std::vector<SavedQuickReply>) {
						notifySavedQuickRepliesChanged(session->uniqueId());
						finish(true, headerMsgId, QString());
					});
			}).fail([=](const MTP::Error &error) {
				finish(false, headerMsgId, error.type());
			}).send();
		}).fail([=](const MTP::Error &error) {
			finish(false, 0, error.type());
		}).send();
	};

	if (cleanOrig.isEmpty()) {
		createNew();
		return;
	}

	auto existing = std::optional<SavedQuickReply>();
	const auto cachedIt = _savedQuickReplyCache.find(session->uniqueId());
	if (cachedIt != end(_savedQuickReplyCache)) {
		for (const auto &entry : cachedIt->second) {
			if (!QString::compare(entry.name, cleanOrig, Qt::CaseInsensitive)) {
				existing = entry;
				break;
			}
		}
	}
	if (!existing) {
		const auto scanned = scanSavedQuickReplies(
			collectLoadedSavedMessages(session, {}));
		for (const auto &entry : scanned) {
			if (!QString::compare(entry.name, cleanOrig, Qt::CaseInsensitive)) {
				existing = entry;
				break;
			}
		}
	}
	if (!existing || !existing->headerId) {
		createNew();
		return;
	}

	const auto found = *existing;
	const auto finishUpdate = [=] {
		loadSavedQuickReplies(
			session,
			[=](std::vector<SavedQuickReply>) {
				notifySavedQuickRepliesChanged(session->uniqueId());
				finish(true, found.headerId, QString());
			});
	};

	const auto updateTextOrAddReply = [=] {
		if (hasMedia && !found.isTagStyle) {
			sendMediaRepliesToHeader(
				session,
				found.headerId,
				trimmedText,
				mediaPaths);
			finishUpdate();
			return;
		}
		if (found.isTagStyle) {
			if (!found.primaryTextId || trimmedText.isEmpty()) {
				finishUpdate();
				return;
			}
			const auto newTagText = u"#"_q + cleanNew + u" "_q + trimmedText;
			session->api().request(MTPmessages_EditMessage(
				MTP_flags(MTPmessages_EditMessage::Flag::f_message),
				self->input(),
				MTP_int(found.primaryTextId.bare),
				MTP_string(newTagText),
				MTPInputMedia(),
				MTPReplyMarkup(),
				MTPVector<MTPMessageEntity>(),
				MTP_int(0),
				MTP_int(0),
				MTP_int(0)
			)).done([=](const MTPUpdates &updates) {
				session->api().applyUpdates(updates);
				finishUpdate();
			}).fail([=](const MTP::Error &error) {
				if (error.type() == u"MESSAGE_NOT_MODIFIED"_q) {
					finishUpdate();
				} else {
					finish(false, found.headerId, error.type());
				}
			}).send();
			return;
		}

		if (trimmedText.isEmpty()) {
			finishUpdate();
			return;
		}
		if (found.primaryTextId) {
			session->api().request(MTPmessages_EditMessage(
				MTP_flags(MTPmessages_EditMessage::Flag::f_message),
				self->input(),
				MTP_int(found.primaryTextId.bare),
				MTP_string(trimmedText),
				MTPInputMedia(),
				MTPReplyMarkup(),
				MTPVector<MTPMessageEntity>(),
				MTP_int(0),
				MTP_int(0),
				MTP_int(0)
			)).done([=](const MTPUpdates &updates) {
				session->api().applyUpdates(updates);
				finishUpdate();
			}).fail([=](const MTP::Error &error) {
				if (error.type() == u"MESSAGE_NOT_MODIFIED"_q) {
					finishUpdate();
				} else {
					finish(false, found.headerId, error.type());
				}
			}).send();
			return;
		}

		const auto replyTo = MTP_inputReplyToMessage(
			MTP_flags(0),
			MTP_int(found.headerId.bare),
			MTPint(),
			MTPInputPeer(),
			MTPstring(),
			MTPVector<MTPMessageEntity>(),
			MTPint(),
			MTPInputPeer(),
			MTPint());
		session->api().request(MTPmessages_SendMessage(
			MTP_flags(MTPmessages_SendMessage::Flag::f_reply_to),
			self->input(),
			replyTo,
			MTP_string(trimmedText),
			MTP_long(base::RandomValue<uint64>()),
			MTPReplyMarkup(),
			MTPVector<MTPMessageEntity>(),
			MTP_int(0),
			MTP_int(0),
			MTP_inputPeerEmpty(),
			MTPInputQuickReplyShortcut(),
			MTP_long(0),
			MTP_long(0),
			MTPSuggestedPost()
		)).done([=](const MTPUpdates &updates) {
			session->api().applyUpdates(updates);
			finishUpdate();
		}).fail([=](const MTP::Error &error) {
			finish(false, found.headerId, error.type());
		}).send();
	};

	if (!found.isTagStyle && found.name != cleanNew) {
		session->api().request(MTPmessages_EditMessage(
			MTP_flags(MTPmessages_EditMessage::Flag::f_message),
			self->input(),
			MTP_int(found.headerId.bare),
			MTP_string(u"/"_q + cleanNew),
			MTPInputMedia(),
			MTPReplyMarkup(),
			MTPVector<MTPMessageEntity>(),
			MTP_int(0),
			MTP_int(0),
			MTP_int(0)
		)).done([=](const MTPUpdates &updates) {
			session->api().applyUpdates(updates);
			updateTextOrAddReply();
		}).fail([=](const MTP::Error &error) {
			if (error.type() == u"MESSAGE_NOT_MODIFIED"_q) {
				updateTextOrAddReply();
			} else {
				finish(false, found.headerId, error.type());
			}
		}).send();
	} else {
		updateTextOrAddReply();
	}
}

void deleteSavedQuickReply(
		not_null<Main::Session*> session,
		const QString &name,
		Fn<void(bool ok)> done) {
	const auto clean = normalizedShortcutName(name);
	if (clean.isEmpty()) {
		if (done) {
			done(false);
		}
		return;
	}
	auto foundIds = std::vector<MsgId>();
	const auto cachedIt = _savedQuickReplyCache.find(session->uniqueId());
	if (cachedIt != end(_savedQuickReplyCache)) {
		for (const auto &entry : cachedIt->second) {
			if (!QString::compare(entry.name, clean, Qt::CaseInsensitive)) {
				foundIds = entry.allMessageIds;
				break;
			}
		}
	}
	if (foundIds.empty()) {
		const auto scanned = scanSavedQuickReplies(
			collectLoadedSavedMessages(session, {}));
		for (const auto &entry : scanned) {
			if (!QString::compare(entry.name, clean, Qt::CaseInsensitive)) {
				foundIds = entry.allMessageIds;
				break;
			}
		}
	}
	if (foundIds.empty()) {
		if (done) {
			done(false);
		}
		return;
	}

	const auto selfPeerId = session->userPeerId();
	const auto selfHistory = session->data().history(selfPeerId);
	MessageIdsList loadedList;
	QVector<MTPint> unloadedMtpIds;
	for (const auto msgId : foundIds) {
		const auto fullId = FullMsgId(selfPeerId, msgId);
		if (session->data().message(fullId)) {
			loadedList.push_back(fullId);
		} else {
			unloadedMtpIds.push_back(MTP_int(msgId.bare));
		}
	}
	if (!loadedList.empty()) {
		session->data().histories().deleteMessages(loadedList, false);
	}
	if (!unloadedMtpIds.isEmpty()) {
		session->data().histories().deleteMessages(
			selfHistory,
			unloadedMtpIds,
			false);
	}
	loadSavedQuickReplies(
		session,
		[=](std::vector<SavedQuickReply>) {
			notifySavedQuickRepliesChanged(session->uniqueId());
			if (done) {
				done(true);
			}
		});
}

void initForSession(not_null<Main::Session*> session) {
	static bool stateLoaded = false;
	if (!stateLoaded) {
		stateLoaded = true;
		loadState();
	}

	// Ensure shortcut list starts loading for premium quick replies and
	// pre-populate Saved Messages quick reply cache for non-Premium fallback.
	session->data().shortcutMessages().preloadShortcuts();
	loadSavedQuickReplies(session);

	const auto sid = session->uniqueId();
	session->lifetime().add([=] {
		_savedQuickReplyCache.erase(sid);
		_savedQuickRepliesChanged.erase(sid);
	});

	// Subscribe to every new item added to this session's data store.
	// Process incoming messages for auto-reply and outgoing messages for no-reply timeout.
	session->data().newItemAdded(
	) | rpl::on_next([](not_null<HistoryItem*> item) {
		if (item->history()->peer->isSelf() && item->isRegular() && !item->isBusinessShortcut()) {
			const auto session = &item->history()->session();
			dispatchToMainThread(crl::guard(session, [=] {
				if (_savedQuickReplyCache.contains(session->uniqueId())) {
					updateSavedQuickReplyCacheFromPool(
						session,
						collectLoadedSavedMessages(session, {}));
				}
			}), 400);
		}
		if (item->out()) {
			processOutgoingItem(item);
		} else {
			processItem(item);
		}
	}, session->lifetime());

	// When an item is removed (deleted), reset tracking for that peer
	// so auto-reply can fire again.
	session->data().itemRemoved(
	) | rpl::on_next([](not_null<const HistoryItem*> item) {
		const auto session = &item->history()->session();
		const auto sid = session->uniqueId();
		if (item->history()->peer->isSelf()
			&& item->isRegular()
			&& !item->isBusinessShortcut()
			&& _savedQuickReplyCache.contains(sid)) {
			updateSavedQuickReplyCacheFromPool(
				session,
				collectLoadedSavedMessages(session, {}));
		}
		resetPeerTracking(
			sid,
			item->history()->peer->id.value);
	}, session->lifetime());

	session->changes().historyUpdates(
		Data::HistoryUpdate::Flag::MessageSent
	) | rpl::filter([](const Data::HistoryUpdate &update) {
		return update.history->peer->isSelf();
	}) | rpl::on_next([](const Data::HistoryUpdate &update) {
		const auto session = &update.history->session();
		if (_savedQuickReplyCache.contains(session->uniqueId())) {
			updateSavedQuickReplyCacheFromPool(
				session,
				collectLoadedSavedMessages(session, {}));
		}
	}, session->lifetime());

	session->changes().messageUpdates(
		Data::MessageUpdate::Flag::Edited
	) | rpl::filter([](const Data::MessageUpdate &update) {
		return update.item->history()->peer->isSelf();
	}) | rpl::on_next([](const Data::MessageUpdate &update) {
		const auto session = &update.item->history()->session();
		if (_savedQuickReplyCache.contains(session->uniqueId())) {
			updateSavedQuickReplyCacheFromPool(
				session,
				collectLoadedSavedMessages(session, {}));
		}
	}, session->lifetime());
}

} // namespace AyuAutoReply
