// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2025
#include "settings_autoreply.h"

#include "lang_auto.h"
#include "settings_ayu_utils.h"
#include "ayu/ayu_autoreply.h"
#include "ayu/ayu_settings.h"
#include "ayu/ui/boxes/edit_mark_box.h"
#include "data/business/data_shortcut_messages.h"
#include "data/data_session.h"
#include "settings/business/settings_quick_replies.h"
#include "settings/business/settings_shortcut_messages.h"
#include "settings/settings_common.h"
#include "styles/style_settings.h"
#include "ui/layers/generic_box.h"
#include "ui/vertical_list.h"
#include "ui/widgets/buttons.h"
#include "ui/wrap/vertical_layout.h"
#include "main/main_session.h"
#include "window/window_session_controller.h"

namespace Settings {
namespace {

[[nodiscard]] int DelayToIndex(int delayMs) {
	switch (delayMs) {
	case 0: return 0;
	case 1000: return 1;
	case 2000: return 2;
	case 3000: return 3;
	case 5000: return 4;
	default: return 2;
	}
}

[[nodiscard]] int IndexToDelay(int index) {
	switch (index) {
	case 0: return 0;
	case 1: return 1000;
	case 2: return 2000;
	case 3: return 3000;
	case 4: return 5000;
	default: return 2000;
	}
}

[[nodiscard]] int TimeoutToIndex(int minutes) {
	switch (minutes) {
	case 1: return 0;
	case 2: return 1;
	case 5: return 2;
	case 10: return 3;
	case 30: return 4;
	case 60: return 5;
	default: return 2; // default to 5 minutes
	}
}

[[nodiscard]] int IndexToTimeout(int index) {
	switch (index) {
	case 0: return 1;
	case 1: return 2;
	case 2: return 5;
	case 3: return 10;
	case 4: return 30;
	case 5: return 60;
	default: return 5;
	}
}

[[nodiscard]] QString TriggerWordsSummary(const QString &value) {
	const auto trimmed = value.trimmed();
	return trimmed.isEmpty()
		? tr::ayu_AutoReplyTriggerWordsNotSet(tr::now)
		: trimmed;
}

[[nodiscard]] QString RulesSummary(const QString &value) {
	const auto lines = value.trimmed().split(
		QRegularExpression(u"[\\n\\r]+"_q),
		Qt::SkipEmptyParts);
	// Count only valid "word=shortcut" lines.
	int valid = 0;
	for (const auto &line : lines) {
		if (line.contains(u'=')) {
			++valid;
		}
	}
	if (valid == 0) {
		return tr::ayu_AutoReplyRulesNotSet(tr::now);
	}
	if (valid == 1) {
		// Show the single rule inline.
		for (const auto &line : lines) {
			if (line.contains(u'=')) {
				return line.trimmed();
			}
		}
	}
	return tr::ayu_AutoReplyRulesCount(tr::now, lt_count, valid);
}

[[nodiscard]] QString ReplyMessageSummary(const QString &value) {
	const auto trimmed = value.trimmed();
	return trimmed.isEmpty()
		? tr::ayu_AutoReplyMessageNotSet(tr::now)
		: trimmed;
}

[[nodiscard]] QString CombinedShortcuts(const QString &primary, const QString &extra) {
	QStringList result;
	const auto add = [&](const QString &value) {
		const auto trimmed = value.trimmed();
		if (trimmed.isEmpty()) {
			return;
		}
		for (const auto &existing : result) {
			if (!QString::compare(existing, trimmed, Qt::CaseInsensitive)) {
				return;
			}
		}
		result.push_back(trimmed);
	};
	add(primary);
	for (const auto &entry : extra.split(QRegularExpression(u"[,;|\\n\\r]+"_q), Qt::SkipEmptyParts)) {
		add(entry);
	}
	return result.join(u'\n');
}

[[nodiscard]] QString ShortcutListSummary(const QString &value) {
	const auto lines = value.split(QRegularExpression(u"[\\n\\r]+"_q), Qt::SkipEmptyParts);
	if (lines.empty()) {
		return tr::ayu_AutoReplyMessageNotSet(tr::now);
	}
	if (lines.size() == 1) {
		return lines.front().trimmed();
	}
	return tr::ayu_AutoReplyMultipleRepliesCount(tr::now, lt_count, lines.size());
}

} // namespace

rpl::producer<QString> AyuAutoReply::title() {
	return tr::ayu_AutoReplyTitle();
}

AyuAutoReply::AyuAutoReply(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
	: Section(parent) {
	setupContent(controller);
}

void AyuAutoReply::setupContent(not_null<Window::SessionController*> controller) {
	const auto content = Ui::CreateChild<Ui::VerticalLayout>(this);
	const auto currentSessionId = controller->session().uniqueId();
	const auto initialConfig = AyuSettings::getAutoReplyConfigForSession(currentSessionId);
	const auto updateConfig = [=](auto &&mutator) {
		auto cfg = AyuSettings::getAutoReplyConfigForSession(currentSessionId);
		mutator(cfg);
		AyuSettings::setAutoReplyConfigForSession(currentSessionId, cfg);
		AyuSettings::save();
	};

	AddSkip(content);
	AddSubsectionTitle(content, tr::ayu_AutoReplyTitle());

	AddButtonWithIcon(
		content,
		tr::ayu_AutoReplyToggle(),
		st::settingsButtonNoIcon
	)->toggleOn(
		rpl::single(initialConfig.enabled)
	)->toggledValue(
	) | rpl::on_next(
		[=](bool enabled) {
			AyuSettings::setAutoReplyEnabledForSession(currentSessionId, enabled);
			AyuSettings::save();
		},
		content->lifetime());

	AddSkip(content);
	AddDivider(content);
	AddSkip(content);

	AddSubsectionTitle(content, tr::ayu_AutoReplyMessage());

	const auto shortcutsValue = content->lifetime().make_state<rpl::variable<QString>>(
		ShortcutListSummary(CombinedShortcuts(
			initialConfig.message,
			initialConfig.messages)));
	const auto quickReplyValue = content->lifetime().make_state<rpl::variable<QString>>(
		ShortcutListSummary(CombinedShortcuts(
			initialConfig.message,
			initialConfig.messages)));

	AddButtonWithLabel(
		content,
		tr::ayu_AutoReplyMessage(),
		shortcutsValue->value(),
		st::settingsButtonNoIcon
	)->addClickHandler([=] {
		const auto cfg = AyuSettings::getAutoReplyConfigForSession(currentSessionId);
		auto box = Box<EditMarkBox>(
			tr::ayu_AutoReplyMessage(),
			CombinedShortcuts(cfg.message, cfg.messages),
			tr::ayu_AutoReplyMessagePlaceholder(tr::now),
			[=](const QString &value) {
				const auto lines = value.split(QRegularExpression(u"[,;|\\n\\r]+"_q), Qt::SkipEmptyParts);
				QStringList cleaned;
				for (const auto &line : lines) {
					const auto trimmed = line.trimmed();
					if (!trimmed.isEmpty()) {
						cleaned.push_back(trimmed);
					}
				}
				updateConfig([&](AyuSettings::AutoReplyAccountConfig &c) {
					c.message = cleaned.isEmpty() ? QString() : cleaned.front();
					c.messages = cleaned.size() > 1
						? cleaned.mid(1).join(u'\n')
						: QString();
				});
				const auto summary = ShortcutListSummary(cleaned.join(u'\n'));
				shortcutsValue->force_assign(summary);
				quickReplyValue->force_assign(summary);
			});
		Ui::show(std::move(box));
	});

	AddSkip(content);
	AddDividerText(content, tr::ayu_AutoReplyMessageHint());
	AddSkip(content);

	// ── First Message Quick Reply ────────────────────────────────────────────
	AddSubsectionTitle(content, tr::ayu_AutoReplyFirstMessageTitle());

	AddButtonWithIcon(
		content,
		tr::ayu_AutoReplyFirstMessageToggle(),
		st::settingsButtonNoIcon
	)->toggleOn(
		rpl::single(initialConfig.firstMessageEnabled)
	)->toggledValue(
	) | rpl::filter(
		[=](bool enabled) {
			return (enabled != AyuSettings::getAutoReplyConfigForSession(currentSessionId).firstMessageEnabled);
		}
	) | rpl::on_next(
		[=](bool enabled) {
			updateConfig([=](AyuSettings::AutoReplyAccountConfig &c) {
				c.firstMessageEnabled = enabled;
			});
		},
		content->lifetime());

	const auto firstMsgValue = content->lifetime().make_state<rpl::variable<QString>>(
		ReplyMessageSummary(initialConfig.firstMessage));

	AddButtonWithLabel(
		content,
		tr::ayu_AutoReplyFirstMessage(),
		firstMsgValue->value(),
		st::settingsButtonNoIcon
	)->addClickHandler([=] {
		const auto cfg = AyuSettings::getAutoReplyConfigForSession(currentSessionId);
		auto box = Box<EditMarkBox>(
			tr::ayu_AutoReplyFirstMessage(),
			cfg.firstMessage,
			tr::ayu_AutoReplyMessagePlaceholder(tr::now),
			[=](const QString &value) {
				updateConfig([&](AyuSettings::AutoReplyAccountConfig &c) {
					c.firstMessage = value;
				});
				firstMsgValue->force_assign(ReplyMessageSummary(value));
			});
		Ui::show(std::move(box));
	});

	AddSkip(content);
	AddDividerText(content, tr::ayu_AutoReplyFirstMessageHint());
	AddSkip(content);

	// ── Timing ───────────────────────────────────────────────────────────────
	AddButtonWithIcon(
		content,
		tr::ayu_AutoReplySimulateTyping(),
		st::settingsButtonNoIcon
	)->toggleOn(
		rpl::single(initialConfig.simulateTyping)
	)->toggledValue(
	) | rpl::filter(
		[=](bool enabled) {
			return (enabled != AyuSettings::getAutoReplyConfigForSession(currentSessionId).simulateTyping);
		}
	) | rpl::on_next(
		[=](bool enabled) {
			updateConfig([=](AyuSettings::AutoReplyAccountConfig &c) {
				c.simulateTyping = enabled;
			});
		},
		content->lifetime());

	const auto delayOptions = std::vector<QString>{
		tr::ayu_AutoReplyDelayInstant(tr::now),
		tr::ayu_AutoReplyDelay1s(tr::now),
		tr::ayu_AutoReplyDelay2s(tr::now),
		tr::ayu_AutoReplyDelay3s(tr::now),
		tr::ayu_AutoReplyDelay5s(tr::now),
	};

	AddChooseButtonWithIconAndRightText(
		content,
		controller,
		DelayToIndex(initialConfig.typingDelayMs),
		delayOptions,
		tr::ayu_AutoReplyTypingDelay(),
		tr::ayu_AutoReplyTypingDelay(),
		[=](int index) {
			updateConfig([=](AyuSettings::AutoReplyAccountConfig &c) {
				c.typingDelayMs = IndexToDelay(index);
			});
		});

	AddChooseButtonWithIconAndRightText(
		content,
		controller,
		DelayToIndex(initialConfig.sendingDelayMs),
		delayOptions,
		tr::ayu_AutoReplySendingDelay(),
		tr::ayu_AutoReplySendingDelay(),
		[=](int index) {
			updateConfig([=](AyuSettings::AutoReplyAccountConfig &c) {
				c.sendingDelayMs = IndexToDelay(index);
			});
		});

	AddSkip(content);
	AddDivider(content);
	AddSkip(content);

	// ── Trigger Word Rules ───────────────────────────────────────────────────
	// Each rule links one trigger word to a specific quick reply shortcut.
	// Format per line: "word=shortcutName"  (e.g. "hello=away")
	// The first matching rule wins. When no rules are configured, the global
	// shortcut pool above is used (optionally filtered by trigger words).
	AddSubsectionTitle(content, tr::ayu_AutoReplyRules());

	const auto rulesValue = content->lifetime().make_state<rpl::variable<QString>>(
		RulesSummary(initialConfig.rules));

	AddButtonWithLabel(
		content,
		tr::ayu_AutoReplyRules(),
		rulesValue->value(),
		st::settingsButtonNoIcon
	)->addClickHandler([=] {
		const auto cfg = AyuSettings::getAutoReplyConfigForSession(currentSessionId);
		auto box = Box<EditMarkBox>(
			tr::ayu_AutoReplyRules(),
			cfg.rules,
			tr::ayu_AutoReplyRulesPlaceholder(tr::now),
			[=](const QString &value) {
				updateConfig([&](AyuSettings::AutoReplyAccountConfig &c) {
					c.rules = value;
				});
				rulesValue->force_assign(RulesSummary(value));
			});
		Ui::show(std::move(box));
	});

	AddSkip(content);
	AddDividerText(content, tr::ayu_AutoReplyRulesHint());
	AddSkip(content);

	// ── Legacy trigger-words toggle (used when no rules are configured) ──────
	AddButtonWithIcon(
		content,
		tr::ayu_AutoReplyTriggerWordsOnly(),
		st::settingsButtonNoIcon
	)->toggleOn(
		rpl::single(initialConfig.triggerWordsOnly)
	)->toggledValue(
	) | rpl::filter(
		[=](bool enabled) {
			return (enabled != AyuSettings::getAutoReplyConfigForSession(currentSessionId).triggerWordsOnly);
		}
	) | rpl::on_next(
		[=](bool enabled) {
			updateConfig([=](AyuSettings::AutoReplyAccountConfig &c) {
				c.triggerWordsOnly = enabled;
			});
		},
		content->lifetime());

	const auto triggerWordsValue = content->lifetime().make_state<rpl::variable<QString>>(
		TriggerWordsSummary(initialConfig.triggerWords));

	AddButtonWithLabel(
		content,
		tr::ayu_AutoReplyTriggerWords(),
		triggerWordsValue->value(),
		st::settingsButtonNoIcon
	)->addClickHandler([=] {
		const auto cfg = AyuSettings::getAutoReplyConfigForSession(currentSessionId);
		auto box = Box<EditMarkBox>(
			tr::ayu_AutoReplyTriggerWords(),
			cfg.triggerWords,
			tr::ayu_AutoReplyTriggerWordsPlaceholder(tr::now),
			[=](const QString &value) {
				updateConfig([&](AyuSettings::AutoReplyAccountConfig &c) {
					c.triggerWords = value;
				});
				triggerWordsValue->force_assign(TriggerWordsSummary(value));
			});
		Ui::show(std::move(box));
	});

	AddSkip(content);
	AddDividerText(content, tr::ayu_AutoReplyDescription());
	AddSkip(content);

	// ── No-Reply Follow-up ───────────────────────────────────────────────────
	AddSubsectionTitle(content, tr::ayu_AutoReplyNoReplyTitle());

	AddButtonWithIcon(
		content,
		tr::ayu_AutoReplyNoReplyToggle(),
		st::settingsButtonNoIcon
	)->toggleOn(
		rpl::single(initialConfig.noReplyEnabled)
	)->toggledValue(
	) | rpl::filter(
		[=](bool enabled) {
			return (enabled != AyuSettings::getAutoReplyConfigForSession(currentSessionId).noReplyEnabled);
		}
	) | rpl::on_next(
		[=](bool enabled) {
			updateConfig([=](AyuSettings::AutoReplyAccountConfig &c) {
				c.noReplyEnabled = enabled;
			});
		},
		content->lifetime());

	const auto timeoutOptions = std::vector<QString>{
		tr::ayu_AutoReplyNoReplyTimeout1m(tr::now),
		tr::ayu_AutoReplyNoReplyTimeout2m(tr::now),
		tr::ayu_AutoReplyNoReplyTimeout5m(tr::now),
		tr::ayu_AutoReplyNoReplyTimeout10m(tr::now),
		tr::ayu_AutoReplyNoReplyTimeout30m(tr::now),
		tr::ayu_AutoReplyNoReplyTimeout1h(tr::now),
	};

	AddChooseButtonWithIconAndRightText(
		content,
		controller,
		TimeoutToIndex(initialConfig.noReplyTimeoutMinutes),
		timeoutOptions,
		tr::ayu_AutoReplyNoReplyTimeout(),
		tr::ayu_AutoReplyNoReplyTimeout(),
		[=](int index) {
			updateConfig([=](AyuSettings::AutoReplyAccountConfig &c) {
				c.noReplyTimeoutMinutes = IndexToTimeout(index);
			});
		});

	const auto noReplyShortcutValue = content->lifetime().make_state<rpl::variable<QString>>(
		ReplyMessageSummary(initialConfig.noReplyShortcut));

	AddButtonWithLabel(
		content,
		tr::ayu_AutoReplyNoReplyShortcut(),
		noReplyShortcutValue->value(),
		st::settingsButtonNoIcon
	)->addClickHandler([=] {
		const auto cfg = AyuSettings::getAutoReplyConfigForSession(currentSessionId);
		auto box = Box<EditMarkBox>(
			tr::ayu_AutoReplyNoReplyShortcut(),
			cfg.noReplyShortcut,
			tr::ayu_AutoReplyMessagePlaceholder(tr::now),
			[=](const QString &value) {
				const auto trimmed = value.trimmed();
				updateConfig([&](AyuSettings::AutoReplyAccountConfig &c) {
					c.noReplyShortcut = trimmed;
				});
				noReplyShortcutValue->force_assign(ReplyMessageSummary(trimmed));
			});
		Ui::show(std::move(box));
	});

	AddButtonWithIcon(
		content,
		tr::ayu_AutoReplyNoReplyOncePerPeer(),
		st::settingsButtonNoIcon
	)->toggleOn(
		rpl::single(initialConfig.noReplyOncePerPeer)
	)->toggledValue(
	) | rpl::filter(
		[=](bool enabled) {
			return (enabled != AyuSettings::getAutoReplyConfigForSession(currentSessionId).noReplyOncePerPeer);
		}
	) | rpl::on_next(
		[=](bool enabled) {
			updateConfig([=](AyuSettings::AutoReplyAccountConfig &c) {
				c.noReplyOncePerPeer = enabled;
			});
		},
		content->lifetime());

	AddSkip(content);
	AddDividerText(content, tr::ayu_AutoReplyNoReplyHint());
	AddSkip(content);

	// ── Quick Reply Manager ──────────────────────────────────────────────────
	AddSubsectionTitle(content, tr::ayu_AutoReplyQuickReplyTitle());

	AddButtonWithIcon(
		content,
		tr::ayu_AutoReplyQuickReplyAdd(),
		st::settingsButtonNoIcon
	)->addClickHandler([=] {
		if (controller->session().premium()) {
			const auto messages = &controller->session().data().shortcutMessages();
			const auto submit = [=](QString name, Fn<void()> close) {
				const auto id = messages->emplaceShortcut(name);
				controller->showSettings(Settings::ShortcutMessagesId(id));
				close();
			};
			controller->show(Box(
				Settings::EditShortcutNameBox,
				QString(),
				crl::guard(content, submit)));
			return;
		}
		controller->show(Box(
			Settings::EditSavedQuickReplyBox,
			controller,
			::AyuAutoReply::SavedQuickReply(),
			true,
			[=](QString savedName, bool added) {
				if (added && !savedName.isEmpty()) {
					const auto cfg = AyuSettings::getAutoReplyConfigForSession(currentSessionId);
					const auto summary = ShortcutListSummary(
						CombinedShortcuts(cfg.message, cfg.messages));
					quickReplyValue->force_assign(summary);
					shortcutsValue->force_assign(summary);
				}
			}));
	});

	AddButtonWithIcon(
		content,
		tr::ayu_AutoReplyQuickReplyEdit(),
		st::settingsButtonNoIcon
	)->addClickHandler([=] {
		controller->showSettings(Settings::QuickRepliesId());
	});

	AddButtonWithLabel(
		content,
		tr::ayu_AutoReplyQuickReplyManage(),
		quickReplyValue->value(),
		st::settingsButtonNoIcon
	)->addClickHandler([=] {
		const auto cfg = AyuSettings::getAutoReplyConfigForSession(currentSessionId);
		auto box = Box<EditMarkBox>(
			tr::ayu_AutoReplyQuickReplyManage(),
			CombinedShortcuts(cfg.message, cfg.messages),
			tr::ayu_AutoReplyMessagePlaceholder(tr::now),
			[=](const QString &value) {
				const auto lines = value.split(QRegularExpression(u"[,;|\\n\\r]+"_q), Qt::SkipEmptyParts);
				QStringList cleaned;
				for (const auto &line : lines) {
					const auto trimmed = line.trimmed();
					if (!trimmed.isEmpty()) {
						cleaned.push_back(trimmed);
					}
				}
				updateConfig([&](AyuSettings::AutoReplyAccountConfig &c) {
					c.message = cleaned.isEmpty() ? QString() : cleaned.front();
					c.messages = cleaned.size() > 1
						? cleaned.mid(1).join(u'\n')
						: QString();
				});
				const auto summary = ShortcutListSummary(cleaned.join(u'\n'));
				quickReplyValue->force_assign(summary);
				shortcutsValue->force_assign(summary);
			});
		Ui::show(std::move(box));
	});

	AddSkip(content);
	AddDividerText(content, tr::ayu_AutoReplyQuickReplyHint());
	AddSkip(content);

	ResizeFitChild(this, content);
}

} // namespace Settings
