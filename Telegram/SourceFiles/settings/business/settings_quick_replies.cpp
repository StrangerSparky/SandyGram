/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "settings/business/settings_quick_replies.h"

#include "ayu/ayu_autoreply.h"
#include "ayu/ayu_settings.h"
#include "boxes/premium_preview_box.h"
#include "core/application.h"
#include "core/file_utilities.h"
#include "data/business/data_shortcut_messages.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "lang/lang_keys.h"
#include "main/main_account.h"
#include "main/main_session.h"
#include "settings/business/settings_recipients_helper.h"
#include "settings/business/settings_shortcut_messages.h"
#include "storage/storage_media_prepare.h"
#include "ui/boxes/confirm_box.h"
#include "ui/chat/attach/attach_prepare.h"
#include "ui/layers/generic_box.h"
#include "ui/text/text_utilities.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/labels.h"
#include "ui/wrap/slide_wrap.h"
#include "ui/wrap/vertical_layout.h"
#include "ui/vertical_list.h"
#include "window/window_session_controller.h"
#include "styles/style_boxes.h"
#include "styles/style_chat_helpers.h"
#include "styles/style_layers.h"
#include "styles/style_settings.h"

#include <QtCore/QFileInfo>

namespace Settings {
namespace {

constexpr auto kShortcutLimit = 32;

class QuickReplies : public BusinessSection<QuickReplies> {
public:
	QuickReplies(
		QWidget *parent,
		not_null<Window::SessionController*> controller);
	~QuickReplies();

	[[nodiscard]] rpl::producer<QString> title() override;

private:
	void setupContent(not_null<Window::SessionController*> controller);

	rpl::variable<int> _count;

};

QuickReplies::QuickReplies(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
: BusinessSection(parent, controller) {
	setupContent(controller);
}

QuickReplies::~QuickReplies() = default;

rpl::producer<QString> QuickReplies::title() {
	return tr::lng_replies_title();
}

void QuickReplies::setupContent(
		not_null<Window::SessionController*> controller) {
	using namespace rpl::mappers;

	const auto content = Ui::CreateChild<Ui::VerticalLayout>(this);

	AddDividerTextWithLottie(content, {
		.lottie = u"writing"_q,
		.lottieSize = st::settingsCloudPasswordIconSize,
		.lottieMargins = st::peerAppearanceIconPadding,
		.showFinished = showFinishes(),
		.about = tr::lng_replies_about(tr::marked),
		.aboutMargins = st::peerAppearanceCoverLabelMargin,
	});
	Ui::AddSkip(content);

	const auto addWrap = content->add(
		object_ptr<Ui::VerticalLayout>(content));

	const auto owner = &controller->session().data();
	const auto messages = &owner->shortcutMessages();

	rpl::combine(
		_count.value(),
		ShortcutsLimitValue(&controller->session())
	) | rpl::on_next([=](int count, int limit) {
		while (addWrap->count()) {
			delete addWrap->widgetAt(0);
		}
		if (!controller->session().premium() || count < limit) {
			const auto add = addWrap->add(object_ptr<Ui::SettingsButton>(
				addWrap,
				tr::lng_replies_add(),
				st::settingsButtonNoIcon
			));

			add->setClickedCallback([=] {
				if (!controller->session().premium()) {
					controller->show(Box(
						EditSavedQuickReplyBox,
						controller,
						AyuAutoReply::SavedQuickReply(),
						false,
						nullptr));
					return;
				}
				const auto submit = [=](QString name, Fn<void()> close) {
					const auto id = messages->emplaceShortcut(name);
					showOther(ShortcutMessagesId(id));
					close();
				};
				controller->show(Box(
					EditShortcutNameBox,
					QString(),
					crl::guard(this, submit)));
			});
			if (count > 0) {
				AddSkip(addWrap);
				AddDivider(addWrap);
				AddSkip(addWrap);
			}
		}
		if (const auto width = content->width()) {
			content->resizeToWidth(width);
		}
	}, lifetime());

	const auto inner = content->add(
		object_ptr<Ui::VerticalLayout>(content));
	rpl::single(rpl::empty) | rpl::then(
		messages->shortcutsChanged()
	) | rpl::on_next([=] {
		auto old = inner->count();

		const auto &shortcuts = messages->shortcuts();
		for (const auto &[_, shortcut]
			: shortcuts.list | ranges::views::reverse) {
			if (!shortcut.count) {
				continue;
			}
			const auto name = shortcut.name;
			AddButtonWithLabel(
				inner,
				rpl::single('/' + name),
				tr::lng_forum_messages(
					lt_count,
					rpl::single(1. * shortcut.count)),
				st::settingsButtonNoIcon
			)->setClickedCallback([=] {
				const auto id = messages->emplaceShortcut(name);
				showOther(ShortcutMessagesId(id));
			});
			if (old) {
				delete inner->widgetAt(0);
				--old;
			}
		}
		while (old--) {
			delete inner->widgetAt(0);
		}
		_count = inner->count();
	}, content->lifetime());

	const auto savedSection = content->add(
		object_ptr<Ui::VerticalLayout>(content));
	const auto rebuildSavedSection = [=](
			const std::vector<AyuAutoReply::SavedQuickReply> &list) {
		while (savedSection->count()) {
			delete savedSection->widgetAt(0);
		}
		if (controller->session().premium() && list.empty()) {
			if (const auto w = content->width()) {
				content->resizeToWidth(w);
			}
			return;
		}
		AddSkip(savedSection);
		AddDivider(savedSection);
		AddSkip(savedSection);
		AddSubsectionTitle(savedSection, tr::ayu_QuickReplySavedTitle());
		if (list.empty()) {
			AddDividerText(savedSection, tr::ayu_QuickReplySavedEmpty());
		} else {
			for (const auto &entry : list) {
				auto preview = entry.previewText.simplified();
				if (preview.isEmpty()) {
					preview = entry.isMedia
						? tr::ayu_QuickReplyMediaSummary(tr::now)
						: tr::lng_forum_messages(
							tr::now,
							lt_count,
							std::max(1, entry.messageCount));
				} else if (preview.size() > 36) {
					preview = preview.left(35) + u"\u2026"_q;
				}
				AddButtonWithLabel(
					savedSection,
					rpl::single('.' + entry.name),
					rpl::single(preview),
					st::settingsButtonNoIcon
				)->setClickedCallback([=] {
					controller->show(Box(
						EditSavedQuickReplyBox,
						controller,
						entry,
						false,
						nullptr));
				});
			}
		}
		if (const auto w = content->width()) {
			content->resizeToWidth(w);
		}
	};

	const auto reloadSaved = [=] {
		AyuAutoReply::loadSavedQuickReplies(
			&controller->session(),
			crl::guard(savedSection, rebuildSavedSection));
	};
	rpl::single(rpl::empty) | rpl::then(
		AyuAutoReply::savedQuickRepliesChanged(&controller->session())
	) | rpl::on_next(reloadSaved, savedSection->lifetime());

	Ui::ResizeFitChild(this, content);
}

[[nodiscard]] bool ValidShortcutName(const QString &name) {
	if (name.isEmpty() || name.size() > kShortcutLimit) {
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

} // namespace

Type QuickRepliesId() {
	return QuickReplies::Id();
}

void EditShortcutNameBox(
		not_null<Ui::GenericBox*> box,
		QString name,
		Fn<void(QString, Fn<void()>)> submit) {
	name = name.trimmed();
	const auto editing = !name.isEmpty();
	box->setTitle(editing
		? tr::lng_replies_edit_title()
		: tr::lng_replies_add_title());
	box->addRow(object_ptr<Ui::FlatLabel>(
		box,
		(editing
			? tr::lng_replies_edit_about()
			: tr::lng_replies_add_shortcut()),
		st::settingsAddReplyLabel));
	const auto field = box->addRow(object_ptr<Ui::InputField>(
		box,
		st::settingsAddReplyField,
		tr::lng_replies_add_placeholder(),
		name));
	box->setFocusCallback([=] {
		field->setFocusFast();
	});
	field->selectAll();
	field->setMaxLength(kShortcutLimit * 2);

	Ui::AddLengthLimitLabel(field, kShortcutLimit);

	const auto callback = [=] {
		const auto name = field->getLastText().trimmed();
		if (!ValidShortcutName(name)) {
			field->showError();
		} else {
			submit(name, [weak = base::make_weak(box)] {
				if (const auto strong = weak.get()) {
					strong->closeBox();
				}
			});
		}
	};
	field->submits(
	) | rpl::on_next(callback, field->lifetime());
	box->addButton(tr::lng_settings_save(), callback);
	box->addButton(tr::lng_cancel(), [=] {
		box->closeBox();
	});
}

void EditSavedQuickReplyBox(
		not_null<Ui::GenericBox*> box,
		not_null<Window::SessionController*> controller,
		AyuAutoReply::SavedQuickReply existing,
		bool defaultAddToAutoReply,
		Fn<void(QString, bool)> done) {
	const auto editing = !existing.name.trimmed().isEmpty();
	box->setTitle(editing
		? tr::ayu_QuickReplyEditSavedTitle()
		: tr::ayu_QuickReplyAddSavedTitle());

	box->addRow(object_ptr<Ui::FlatLabel>(
		box,
		tr::ayu_QuickReplyShortcutLabel(),
		st::settingsAddReplyLabel));
	const auto nameField = box->addRow(object_ptr<Ui::InputField>(
		box,
		st::settingsAddReplyField,
		tr::ayu_QuickReplyShortcutPlaceholder(),
		existing.name));
	nameField->setMaxLength(kShortcutLimit * 2);
	Ui::AddLengthLimitLabel(nameField, kShortcutLimit);

	box->addRow(
		object_ptr<Ui::FlatLabel>(
			box,
			tr::ayu_QuickReplyMessageLabel(),
			st::settingsAddReplyLabel),
		st::boxRowPadding + QMargins(0, st::defaultVerticalListSkip, 0, 0));
	const auto initialText = (existing.isMedia && !existing.primaryTextId)
		? QString()
		: existing.previewText;
	const auto textField = box->addRow(object_ptr<Ui::InputField>(
		box,
		st::defaultInputField,
		Ui::InputField::Mode::MultiLine,
		tr::ayu_QuickReplyMessagePlaceholder(),
		initialText));
	textField->setMaxLength(4096);

	const auto attachedPaths = box->lifetime().make_state<
		rpl::variable<QStringList>>();
	const auto attachedSummary = attachedPaths->value(
	) | rpl::map([](const QStringList &paths) {
		if (paths.isEmpty()) {
			return tr::ayu_QuickReplyMediaNone(tr::now);
		} else if (paths.size() == 1) {
			return QFileInfo(paths.front()).fileName();
		}
		return tr::ayu_QuickReplyMediaCount(
			tr::now,
			lt_count,
			int(paths.size()));
	});
	const auto mediaButton = AddButtonWithLabel(
		box->verticalLayout(),
		tr::ayu_QuickReplyAttachMedia(),
		std::move(attachedSummary),
		st::settingsButtonNoIcon);
	const auto clearWrap = box->verticalLayout()->add(
		object_ptr<Ui::SlideWrap<Ui::SettingsButton>>(
			box->verticalLayout(),
			object_ptr<Ui::SettingsButton>(
				box->verticalLayout(),
				tr::ayu_QuickReplyClearMedia(),
				st::settingsButtonNoIcon)));
	clearWrap->toggle(false, anim::type::instant);
	clearWrap->entity()->setClickedCallback([=] {
		*attachedPaths = QStringList();
		clearWrap->toggle(false, anim::type::normal);
	});
	mediaButton->setClickedCallback([=] {
		const auto show = box->uiShow();
		const auto premium = controller->session().user()->isPremium();
		FileDialog::GetOpenPaths(
			box.get(),
			tr::lng_choose_files(tr::now),
			FileDialog::PhotoVideoFilesFilter(),
			crl::guard(box, [=](FileDialog::OpenResult &&result) {
				if (result.paths.isEmpty()) {
					return;
				}
				const auto maxBatch = std::max(1, Ui::MaxAlbumItems());
				for (int offset = 0; offset < result.paths.size(); offset += maxBatch) {
					const auto chunk = result.paths.mid(offset, maxBatch);
					auto check = Storage::PrepareMediaList(
						chunk,
						st::sendMediaPreviewSize,
						premium);
					if (check.error != Ui::PreparedList::Error::None) {
						using Error = Ui::PreparedList::Error;
						if (check.error == Error::TooLargeFile) {
							show->showToast(tr::lng_forward_send_files_cant(tr::now));
						} else {
							show->showToast(tr::lng_send_image_empty(
								tr::now,
								lt_name,
								QFileInfo(check.errorData).fileName()));
						}
						return;
					}
				}
				*attachedPaths = result.paths;
				clearWrap->toggle(!result.paths.isEmpty(), anim::type::normal);
			}),
			nullptr);
	});

	const auto addToAutoReply = box->addRow(
		object_ptr<Ui::Checkbox>(
			box,
			tr::ayu_QuickReplyUseInAutoReply(tr::now),
			defaultAddToAutoReply),
		st::boxRowPadding + QMargins(0, st::defaultVerticalListSkip, 0, 0));

	if (editing && existing.headerId) {
		box->addRow(
			object_ptr<Ui::SettingsButton>(
				box,
				tr::ayu_QuickReplyOpenSavedMessages(),
				st::settingsButtonNoIcon),
			QMargins(0, st::defaultVerticalListSkip, 0, 0)
		)->setClickedCallback([=] {
			const auto msgId = existing.headerId;
			box->closeBox();
			controller->hideLayer();
			controller->showPeerHistory(
				controller->session().user(),
				Window::SectionShow::Way::ClearStack,
				msgId);
		});
	}

	box->addRow(
		object_ptr<Ui::FlatLabel>(
			box,
			tr::ayu_QuickReplySavedHint(),
			st::boxDividerLabel),
		st::boxRowPadding + QMargins(0, st::defaultVerticalListSkip, 0, 0));

	box->setFocusCallback([=] {
		if (editing) {
			textField->setFocusFast();
		} else {
			nameField->setFocusFast();
		}
	});

	if (editing) {
		box->addLeftButton(tr::lng_box_delete(), [=] {
			const auto boxWeak = base::make_weak(box.get());
			const auto nameToDelete = existing.name;
			controller->show(Ui::MakeConfirmBox({
				.text = tr::ayu_QuickReplyDeleteConfirm(),
				.confirmed = [=](Fn<void()> closeConfirm) {
					closeConfirm();
					AyuAutoReply::deleteSavedQuickReply(
						&controller->session(),
						nameToDelete,
						[=](bool) {
							if (done) {
								done(QString(), false);
							}
							if (const auto strong = boxWeak.get()) {
								strong->closeBox();
							}
						});
				},
				.confirmText = tr::lng_box_delete(),
				.confirmStyle = &st::attentionBoxButton,
			}));
		}, st::attentionBoxButton);
	}

	const auto saving = box->lifetime().make_state<bool>(false);
	const auto submit = [=] {
		if (*saving) {
			return;
		}
		auto name = nameField->getLastText().trimmed();
		if (name.startsWith(u'.') || name.startsWith(u'/')) {
			name = name.mid(1).trimmed();
		}
		if (!ValidShortcutName(name)) {
			nameField->setFocus();
			nameField->showError();
			return;
		}
		const auto text = textField->getLastText().trimmed();
		const auto media = attachedPaths->current();
		if ((!editing || !existing.isMedia) && text.isEmpty() && media.isEmpty()) {
			textField->setFocus();
			textField->showError();
			box->uiShow()->showToast(tr::ayu_QuickReplyNeedContent(tr::now));
			return;
		}

		*saving = true;
		const auto addFlag = addToAutoReply->checked();
		const auto hasMedia = !media.isEmpty();
		const auto boxWeak = base::make_weak(box.get());
		const auto show = box->uiShow();
		AyuAutoReply::saveSavedQuickReply(
			&controller->session(),
			existing.name,
			name,
			text,
			media,
			[=](bool ok, MsgId, QString error) {
				*saving = false;
				if (!ok) {
					if (!error.isEmpty()) {
						show->showToast(error);
					}
					return;
				}
				if (addFlag) {
					const auto sid = controller->session().uniqueId();
					auto cfg = AyuSettings::getAutoReplyConfigForSession(sid);
					const auto hasName = [&](const QString &value) {
						return !QString::compare(
							value.trimmed(),
							name,
							Qt::CaseInsensitive);
					};
					bool already = hasName(cfg.message);
					auto extras = cfg.messages.split(
						QRegularExpression(u"[,;|\\n\\r]+"_q),
						Qt::SkipEmptyParts);
					for (const auto &item : extras) {
						if (hasName(item)) {
							already = true;
							break;
						}
					}
					if (!already) {
						if (cfg.message.trimmed().isEmpty()) {
							cfg.message = name;
						} else {
							extras.push_back(name);
							cfg.messages = extras.join(u'\n');
						}
						AyuSettings::setAutoReplyConfigForSession(sid, cfg);
						AyuSettings::save();
					}
				}
				show->showToast(hasMedia
					? tr::ayu_QuickReplyUploadingToast(tr::now, lt_name, name)
					: tr::ayu_QuickReplySavedToast(tr::now, lt_name, name));
				if (done) {
					done(name, addFlag);
				}
				if (const auto strong = boxWeak.get()) {
					strong->closeBox();
				}
			});
	};

	nameField->submits() | rpl::on_next([=] {
		textField->setFocusFast();
	}, nameField->lifetime());
	box->addButton(tr::lng_settings_save(), submit);
	box->addButton(tr::lng_cancel(), [=] {
		box->closeBox();
	});
}

} // namespace Settings
