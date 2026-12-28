// Contacts.xapp — the address book.
//
// Left: a search, the people by last name, "+ Add Contact", import and export of cards
// (.vcf). Right: the one selected, or the form to change or add one: several numbers and
// addresses, each with what it is, a postal address, a birthday (the Calendar shows it),
// and notes.
//
// The compositor keeps them (com.freebsdx.Contacts). Cards can also be dropped here, or
// opened with it ("text/vcard").

#include "xkit/widget.h"
#include "xkit/application.h"
#include "xkit/translator.h"
#include "xkit/dialog.h"
#include "xkit/file_dialog.h"
#include "xkit/text_call.h"
#include "xkit/toast.h"
#include "xkit/xbus_client.h"
#include "shared/personal_data.h"
#include "shared/protocol.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "shared/icons.h"

using namespace fbx::xkit;
using namespace fbx::shared;
using personal::Contact;

namespace {

constexpr const char* kService = "com.freebsdx.Contacts";
constexpr ThemeRole kBlue = ThemeRole::AccentFill, kGrey = ThemeRole::SurfaceRaised, kRed = ThemeRole::DangerFill;

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string digits(const std::string& s) {
    std::string out;
    for (const char c : s) if (c >= '0' && c <= '9') out += c;
    return out;
}

bool matches(const Contact& c, const std::string& words) {
    const auto in = [&](const std::string& s) { return lower(s).find(words) != std::string::npos; };
    if (in(c.first + " " + c.last) || in(c.last + " " + c.first) || in(c.last + c.first) || in(c.organization) || in(c.address) || in(c.notes)) return true;
    for (const auto& [label, v] : c.emails) if (in(v)) return true;
    const std::string number = digits(words);
    const bool only_number = words.find_first_not_of("0123456789 -+().") == std::string::npos && number.size() > 1;
    for (const auto& [label, v] : c.phones) if (in(v) || (only_number && digits(v).find(number) != std::string::npos)) return true;
    return false;
}

std::shared_ptr<TextWidget> caption(const std::string& text) {
    auto t = std::make_shared<TextWidget>(fbx::xkit::tr(text), textSize(TextRole::Caption));   // (in the desktop's language)
    t->setColor(ThemeRole::TextSecondary);
    return t;
}

std::shared_ptr<ButtonWidget> button(const std::string& text, float w, ThemeRole color, std::function<void()> done) {
    auto b = std::make_shared<ButtonWidget>(fbx::xkit::tr(text));
    b->setFixedSize(w, 30);
    b->setBackgroundColor(color);
    b->setColor(color == kBlue ? ThemeRole::OnAccent : color == kRed ? ThemeRole::OnDanger : ThemeRole::Text);
    b->setBorderRadius(radius::control);
    b->onClick(std::move(done));
    return b;
}

class Contacts {
public:
    std::shared_ptr<Widget> build() {
        auto root = std::make_shared<FlexRow>();
        root->setCrossAxisAlignment(CrossAxisAlignment::Stretch);   // fills the window
        root->addChild(buildLeft());
        right_ = std::make_shared<FlexColumn>();
        right_->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        right_->setFlexGrow(1.0f);
        right_->setBackgroundColor(ThemeRole::Background);
        root->addChild(right_);
        showNone();
        // (Said before the window is there: from then on the desktop asks.)
        XApplication::setOnCloseRequest([this] { leaveForm([] { XApplication::closeWindow(); }); });
        return root;
    }

    void start(XBusClient& xbus, const std::string& open_path) {
        XApplication::setTitle(fbx::xkit::tr("Contacts"));
        xbus.OnBroadcast([this](const XBusMessage& m) {
            if (std::strcmp(m.service_name_, kService) == 0 && m.opcode_ == static_cast<uint32_t>(ContactsOpcode::ContactChanged)) load();
        });
        XApplication::setOnDrop("text/uri-list", [this](float, float, const std::string& uri) {
            std::string path = uri.substr(0, uri.find_first_of("\r\n"));
            if (path.starts_with("file://")) path = path.substr(7);
            if (!lower(path).ends_with(".vcf")) { Toast::show("Drop an address card (.vcf) here"); return; }
            import(XApplication::takeDroppedFile(), path);
        });
        const auto show = [this](const std::string& w) {            // "contact:12"
            if (!w.starts_with("contact:")) return;
            const auto id = static_cast<uint32_t>(personal::intOr(std::string_view(w).substr(8), 1, UINT32_MAX, 0));
            if (form_) { (void)Toast::show("Save or cancel what's open first"); return; }
            selected_ = id;
            if (find(id)) { showDetail(id); showList(); }            // (else once they're read)
        };
        XApplication::setOnOpen(show);
        XApplication::setOnEscape([this] {                         // (the form: closed, asked first if something's typed)
            if (!form_) return false;
            leaveForm([this] { closeForm(); });
            return true;
        });
        if (open_path.starts_with("contact:")) show(open_path);
        else if (!open_path.empty()) import({}, open_path);
        load();
    }

private:
    // ── The list ────────────────────────────────────────────────────────────
    std::shared_ptr<Widget> buildLeft() {
        auto left = std::make_shared<FlexColumn>();
        left->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        left->setFixedSize(280, 0.0f);
        left->setPadding(12);
        left->setGap(8);
        left->setBackgroundColor(ThemeRole::Surface);

        auto search = std::make_shared<TextInputWidget>("");
        search->setPlaceholder(fbx::xkit::tr("Search contacts…"));
        search->setFixedSize(0.0f, 32);
        search->setOnChanged([this](const std::string& q) { words_ = lower(q); showList(); });
        search->setOnSubmit([this](const std::string&) {        // Enter: the first one found
            if (words_.empty()) return;
            const auto first = std::find_if(people_.begin(), people_.end(), [this](const Contact& c) { return matches(c, words_); });
            if (first != people_.end()) leaveForm([this, id = first->id] { showDetail(id); showList(); });
        });
        left->addChild(search);

        list_ = std::make_shared<FlexColumn>();
        list_->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        list_->setGap(2);
        list_->setArrowKeys(true);
        auto scroll = std::make_shared<ScrollViewWidget>(list_);
        scroll->setFlexGrow(1.0f);
        left->addChild(scroll);

        auto add = button("+ Add Contact", 0.0f, kBlue, [this] { leaveForm([this] { showForm(Contact{}); }); });
        add->setFixedSize(0.0f, 36);
        left->addChild(add);
        auto files = std::make_shared<FlexRow>();
        files->setGap(8);
        for (auto& b : {button("Import…", 0.0f, kGrey, [this] { pickToImport(); }), button("Export all…", 0.0f, kGrey, [this] { exportCards(0, "Contacts.vcf"); })}) {
            b->setFlexGrow(1.0f);
            files->addChild(b);
        }
        left->addChild(files);
        return left;
    }

    void load() {
        callWithText<ContactsStatusResponse>(kService, ContactsOpcode::ListAll, 0u, "", [this](const ContactsStatusResponse&, const std::string& text) {
            people_.clear();
            for (const auto& f : personal::readRecords(text)) people_.push_back(personal::contactFrom(f));
            if (selected_ && !find(selected_)) {
                selected_ = 0;
                if (!form_) showNone();
            } else if (selected_ && !form_) showDetail(selected_);
            showList();
        });
    }

    const Contact* find(uint32_t id) const {
        for (const Contact& c : people_) if (c.id == id) return &c;
        return nullptr;
    }

    void showList() {
        list_->clearChildren();
        for (const Contact& c : people_) {                // (they come sorted)
            if (!words_.empty() && !matches(c, words_)) continue;
            auto row = std::make_shared<ButtonWidget>(c.name());
            row->setFixedSize(0.0f, 44);
            row->setKey(std::to_string(c.id));
            row->setChosen(c.id == selected_);
            row->setBackgroundColor(c.id == selected_ ? ThemeRole::AccentSubtle : ThemeRole::None);
            row->onClick([this, id = c.id] { leaveForm([this, id] { showDetail(id); showList(); }); });
            list_->addChild(row);
        }
        if (!list_->children().empty()) return;
        auto hint = std::make_shared<TextWidget>(fbx::xkit::tr(people_.empty() ? "No contacts" : "No results"), 13.0f);
        hint->setColor(ThemeRole::TextSecondary);
        hint->setPadding(12);
        list_->addChild(hint);
    }

    // ── One of them ─────────────────────────────────────────────────────────
    void showNone() {
        form_ = false;
        right_->clearChildren();
        auto hint = std::make_shared<TextWidget>(fbx::xkit::tr("Select a contact"), textSize(TextRole::Subtitle));
        hint->setColor(ThemeRole::TextSecondary);
        hint->setPadding(40);
        right_->addChild(hint);
    }

    // What's under the title, in a view that scrolls.
    std::shared_ptr<FlexColumn> page(float gap) {
        auto col = std::make_shared<FlexColumn>();
        col->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        col->setPadding(20);
        col->setGap(gap);
        auto scroll = std::make_shared<ScrollViewWidget>(col);
        scroll->setFlexGrow(1.0f);
        right_->addChild(scroll);
        return col;
    }

    void showDetail(uint32_t id) {
        const Contact* found = find(id);
        if (!found) return showNone();
        const Contact c = *found;
        selected_ = id;
        form_ = false;
        right_->clearChildren();

        auto head = std::make_shared<FlexRow>();
        head->setCrossAxisAlignment(CrossAxisAlignment::Center);
        head->setPadding(20);
        head->setGap(8);
        auto name = std::make_shared<TextWidget>(c.name(), textSize(TextRole::LargeTitle));
        name->setColor(1.0f, 1.0f, 1.0f, 1.0f);
        name->setFlexGrow(1.0f);
        head->addChild(name);
        head->addChild(button("Edit", 60, kGrey, [this, c] { showForm(c); }));
        head->addChild(button("Export…", 80, kGrey, [this, c] { exportCards(c.id, c.name() + ".vcf"); }));
        head->addChild(button("Delete", 70, kRed, [c] {
            Dialog::confirm("Delete this contact?", fbx::xkit::trf("{0} will be gone for good.", {personal::cut(c.name(), 60)}), "Delete", [c] {
                callWithText<ContactsStatusResponse>(kService, ContactsOpcode::Delete, ContactsIdRequest{c.id, {}}, "", [](const ContactsStatusResponse& r, const std::string&) {
                    if (!r.success_) Toast::show("Couldn't be deleted from the disk");
                });
            });
        }));
        right_->addChild(head);
        right_->addChild(std::make_shared<DividerWidget>());

        auto fields = page(16);
        const auto field = [&](const std::string& label, const std::string& value) {
            if (value.empty()) return;
            auto col = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{caption(label)});
            col->setGap(4);
            for (size_t at = 0; at <= value.size();) {      // (a TextWidget is one line)
                const size_t nl = std::min(value.find('\n', at), value.size());
                auto line = std::make_shared<TextWidget>(value.substr(at, nl - at), textSize(TextRole::Subtitle));
                line->setColor(ThemeRole::Text);
                col->addChild(line);
                at = nl + 1;
            }
            fields->addChild(col);
        };
        for (const auto& [label, v] : c.phones) field(label.empty() ? "Phone" : label, v);
        for (const auto& [label, v] : c.emails) field(label.empty() ? "Email" : label == "Email" ? label : label + " email", v);
        field("Organization", c.organization);
        field("Address", c.address);
        if (c.birth_month) {
            static constexpr const char* kMonth[] = {"", "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
            field("Birthday", fbx::xkit::korean() ? (c.birth_year ? std::to_string(c.birth_year) + "년 " : "") + std::to_string(c.birth_month) + "월 " + std::to_string(c.birth_day) + "일"
                                          : std::string(kMonth[c.birth_month]) + " " + std::to_string(c.birth_day) + (c.birth_year ? ", " + std::to_string(c.birth_year) : ""));
        }
        field("Notes", c.notes);
    }

    // ── The form ────────────────────────────────────────────────────────────
    // Numbers or addresses: rows of what it is, the value, and a button to take it away.
    struct Rows {
        std::vector<std::string> kinds;
        std::string hint, add;
        std::function<void(const std::string&)> enter;
        struct Row { std::shared_ptr<DropdownWidget> kind; std::shared_ptr<TextInputWidget> value; std::vector<std::string> options; };
        std::vector<Row> rows;
        std::shared_ptr<FlexColumn> col = std::make_shared<FlexColumn>();

        void append(const std::string& label, const std::string& value, bool focus = false) {
            int at = 0;
            const auto it = std::find(kinds.begin(), kinds.end(), label);
            if (it != kinds.end()) at = static_cast<int>(it - kinds.begin());
            auto options = kinds;
            if (it == kinds.end() && !label.empty()) {      // one from another address book: kept
                at = static_cast<int>(options.size());
                options.push_back(label);
            }
            // (Shown in the desktop's language; kept as the English, or theirs.)
            std::vector<std::string> shown;
            for (const auto& o : options) shown.push_back(fbx::xkit::tr(o));
            Row r{std::make_shared<DropdownWidget>(shown, at), std::make_shared<TextInputWidget>(value), options};
            r.value->setPlaceholder(fbx::xkit::tr(hint));
            r.value->setOnSubmit(enter);
            r.value->setFixedSize(0.0f, 32);
            r.value->setFlexGrow(1.0f);
            r.value->setAccessibilityLabel(fbx::xkit::tr(hint));
            if (focus) r.value->setAutofocus(true);
            rows.push_back(std::move(r));
        }
        void show() {
            col->clearChildren();
            col->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
            col->setGap(6);
            for (const Row& r : rows) {
                auto away = button(ICON_CLOSE, 32, kGrey, [this, value = r.value] {
                    std::erase_if(rows, [&](const Row& x) { return x.value == value; });
                    show();
                });
                away->setFixedSize(32, 32);
                away->setAccessibilityLabel(fbx::xkit::tr("Remove"));
                auto line = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{std::make_shared<ContainerWidget>(104.0f, 32.0f, r.kind), r.value, away});
                line->setCrossAxisAlignment(CrossAxisAlignment::Center);
                line->setGap(6);
                col->addChild(line);
            }
            auto more = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{button(add, 130, kGrey, [this] { append("", "", true); show(); })});
            col->addChild(more);
        }
        [[nodiscard]] std::vector<Contact::Labelled> values() const {
            std::vector<Contact::Labelled> out;
            for (const Row& r : rows) if (r.value->text().find_first_not_of(' ') != std::string::npos) out.emplace_back(r.kind->selected() >= 0 && r.kind->selected() < static_cast<int>(r.options.size()) ? r.options[static_cast<size_t>(r.kind->selected())] : r.kind->selectedLabel(), r.value->text());
            return out;
        }
    };

    // Before what would put something else in the form's place: what was typed there isn't
    // dropped without a word.
    void leaveForm(std::function<void()> then) {
        if (!form_ || filled_() == as_opened_) return then();
        Dialog::confirm("Discard your changes?", "What you've written will be gone.", "Discard", std::move(then));
    }

    void closeForm() {
        if (selected_) showDetail(selected_);
        else showNone();
    }

    void showForm(const Contact& c) {
        form_ = true;
        right_->clearChildren();
        auto title = std::make_shared<TextWidget>(fbx::xkit::tr(c.id ? "Edit Contact" : "New Contact"), textSize(TextRole::Title));
        title->setColor(1.0f, 1.0f, 1.0f, 1.0f);
        title->setPadding(20);
        right_->addChild(title);
        right_->addChild(std::make_shared<DividerWidget>());

        auto form = page(12);
        const auto labelled = [&](const std::string& label, const std::shared_ptr<Widget>& what) {
            auto col = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{caption(label), what});
            col->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
            col->setGap(4);
            form->addChild(col);
        };
        saves_ = nullptr;                                 // (below: Enter in a field of one line is Save)
        const auto enter = [this](const std::string&) { if (saves_) saves_(); };
        const auto input = [&](const std::string& label, const std::string& hint, const std::string& value) {
            auto in = std::make_shared<TextInputWidget>(value);
            in->setPlaceholder(fbx::xkit::tr(hint));
            in->setOnSubmit(enter);
            in->setFixedSize(0.0f, 32);
            in->setAccessibilityLabel(fbx::xkit::tr(label));
            labelled(label, in);
            return in;
        };
        const auto lines = [&](const std::string& label, const std::string& hint, const std::string& value) {
            auto in = std::make_shared<MultilineTextInputWidget>(value);
            in->setPlaceholder(fbx::xkit::tr(hint));
            in->setPadding(8);
            in->setAccessibilityLabel(fbx::xkit::tr(label));
            in->setBackgroundColor(ThemeRole::Surface);
            in->setBorderRadius(radius::control);
            auto view = std::make_shared<ScrollViewWidget>(in);
            view->setFixedSize(0.0f, 84);
            labelled(label, view);
            return in;
        };

        auto first = input("First name", "First name", c.first);
        first->setAutofocus(true);                        // ready to type into
        auto last = input("Last name", "Last name", c.last);
        phones_ = {{"Mobile", "Home", "Work", "Fax", "Phone"}, "Phone number", "+ Phone number", enter, {}};
        emails_ = {{"Email", "Home", "Work"}, "Email address", "+ Email address", enter, {}};
        for (const auto& [label, v] : c.phones) phones_.append(label, v);
        for (const auto& [label, v] : c.emails) emails_.append(label, v);
        if (c.phones.empty()) phones_.append("", "");
        if (c.emails.empty()) emails_.append("", "");
        phones_.show();
        emails_.show();
        labelled("Phone", phones_.col);
        labelled("Email", emails_.col);
        auto organization = input("Organization", "Organization", c.organization);
        auto address = lines("Address", "Address", c.address);
        auto birthday = input("Birthday", "1990-12-24, or 12-24 without the year", c.birth_year ? personal::birthdayText(c) : c.birth_month ? personal::birthdayText(c).substr(2) : "");
        auto notes = lines("Notes", "Notes", c.notes);

        auto wrong = std::make_shared<TextWidget>("", textSize(TextRole::Body));
        wrong->setColor(ThemeRole::Danger);
        const auto typed = [=, this, old = c] {
            Contact n = old;
            n.first = first->text();
            n.last = last->text();
            n.phones = phones_.values();
            n.emails = emails_.values();
            n.organization = organization->text();
            n.address = address->text();
            n.notes = notes->text();
            return n;
        };
        filled_ = [typed, birthday] { return personal::writeAll<Contact>({typed()}) + birthday->text(); };
        as_opened_ = filled_();
        saves_ = [=, this] {
            Contact n = typed();
            if (n.name().empty()) return wrong->setText(fbx::xkit::tr("Enter a name, a number or an address."));
            if (!personal::setBirthday(n, birthday->text())) return wrong->setText(fbx::xkit::tr("Enter the birthday like 1990-12-24, or 12-24."));
            if (saving_) return;                                    // (Enter twice: one contact)
            saving_ = true;
            callWithText<ContactsStatusResponse>(kService, n.id ? ContactsOpcode::Update : ContactsOpcode::Add, 0u, personal::writeAll<Contact>({n}),
                                                 [this, wrong](const ContactsStatusResponse& r, const std::string&) {
                saving_ = false;
                if (!r.success_) return wrong->setText(fbx::xkit::tr(r.id_ ? "Couldn't be saved. Is the disk full?" : "This contact was deleted meanwhile."));
                selected_ = r.id_;
                form_ = false;
                saves_ = nullptr;                                 // (saved: Enter once more isn't another)
                load();
            });
        };
        auto save = button("Save", 80, kBlue, [this] { if (saves_) saves_(); });
        auto cancel = button("Cancel", 80, kGrey, [this] { closeForm(); });
        save->setFixedSize(80, 36);
        cancel->setFixedSize(80, 36);
        auto row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{save, cancel, wrong});
        row->setCrossAxisAlignment(CrossAxisAlignment::Center);
        row->setPadding(20);
        row->setGap(12);
        right_->addChild(row);
    }

    // ── Cards ───────────────────────────────────────────────────────────────
    void pickToImport() {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        XFileDialog::pickToOpen(*bus, fbx::xkit::tr("Import contacts (.vcf)"), "", [this](XFileDialog::Picked p) {
            if (p.fd) import(std::move(p.fd), p.path);
            else if (!p.cancelled) Toast::show("Couldn't open that file");
        });
    }

    // The file itself, or (as the app was started with it) its path.
    void import(fbx::xserver::UniqueFd file, const std::string& path) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        ContactsImportRequest req{};
        std::strncpy(req.path_, path.c_str(), sizeof(req.path_) - 1);
        std::optional<fbx::xserver::UniqueFd> fd;
        if (file) fd = std::move(file);
        bus->Call(kService, static_cast<uint32_t>(ContactsOpcode::ImportVCard), {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [](const XBusMessage& m) {
            ContactsStatusResponse r{};
            std::memcpy(&r, m.payload_, sizeof(r));
            Toast::show(!r.count_ ? "No contacts found in that file" : !r.success_ ? "The contacts couldn't be saved. Is the disk full?"
                        : fbx::xkit::trf(r.count_ == 1 ? "Imported {0} contact" : "Imported {0} contacts", {std::to_string(r.count_)}));
        }, std::move(fd));
    }

    void exportCards(uint32_t id, std::string name) {
        std::replace(name.begin(), name.end(), '/', '-');
        callWithText<ContactsStatusResponse>(kService, ContactsOpcode::ExportVCard, ContactsIdRequest{id, {}}, "",
                                             [name](const ContactsStatusResponse& r, const std::string& cards) {
            auto* bus = XApplication::getBus();
            if (!r.success_ || !bus) { Toast::show("No contacts to export"); return; }
            XFileDialog::pickToSave(*bus, fbx::xkit::tr("Export contacts"), name, [cards](XFileDialog::Picked p) {
                if (p.cancelled) return;
                Toast::show(writeWhole(p.fd.get(), cards) ? "Exported" : "Couldn't write that file");
            });
        });
    }

    std::vector<Contact> people_;
    std::string words_;
    uint32_t selected_ = 0;
    bool form_ = false;                // being filled in: not to be replaced
    std::function<std::string()> filled_;   // all that's in it now
    std::string as_opened_;
    std::function<void()> saves_;           // its Save
    bool saving_ = false;
    Rows phones_, emails_;
    std::shared_ptr<FlexColumn> list_, right_;
};

}  // namespace

int main(int argc, char** argv) {
    std::string open_path;                              // --open <path>: a card to import, or "contact:12"
    for (int i = 1; i + 1 < argc; ++i) if (std::strcmp(argv[i], "--open") == 0) open_path = argv[i + 1];
    static Contacts contacts;
    auto root = contacts.build();
    return XApplication::Run(root, "/tmp/freebsdx.sock", false, false, [open_path](XBusClient& xbus) { contacts.start(xbus, open_path); });
}
