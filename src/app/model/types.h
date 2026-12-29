// The data model: plain structs owned by model::Store (store.h).
//
// Memory rules: users and conversations are referred to by a 32-bit index
// into the Store (UserRef / ConvRef) instead of repeating their id strings in
// every message and reaction; a message keeps only its raw mrkdwn (the view
// parses it when it lays the message out, and caches the layout, not a second
// copy of the text); rarely present parts (files, attachments, bot identity)
// live behind one pointer so an ordinary message stays small.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace model {

// A Slack message timestamp, "1758445200.123456", held as epoch microseconds.
// It is the message's identity AND its time AND its sort key — Slack's ts is
// all three, and an int compares and stores far cheaper than the string.
// Backends whose ids are not clocks synthesise a unique, ordered Ts.
using Ts = int64_t;
Ts             parseTs(std::string_view s); // 0 when malformed
std::string    formatTs(Ts ts);             // "1758445200.123456"
inline int64_t tsSecs(Ts ts) {
    return ts / 1000000;
}

using UserRef             = uint32_t;
using ConvRef             = uint32_t;
constexpr UserRef kNoUser = UINT32_MAX;
constexpr ConvRef kNoConv = UINT32_MAX;

struct User {
    std::string id;          // "U0MIRA"
    std::string name;        // handle: "mira"
    std::string displayName; // the shown name, "Mira Okafor" or "Mira"; may be empty
    // The two names a service keeps apart (Slack's real_name and
    // display_name; either may be empty): displayName is made from them per
    // Store::realNames(). Both empty: displayName is the backend's own.
    std::string realName, profileName;
    std::string title;
    std::string email;
    std::string avatar;      // local path or URL
    std::string statusEmoji; // shortcode without colons
    std::string statusText;
    // When the status ends (epoch secs, 0 = never). The service clears it
    // then but tells nobody outside the user's own org (Slack Connect):
    // Store::clearEndedStatuses drops it here.
    int64_t     statusExpiry = 0;
    int32_t     tzOffset     = 0; // seconds east of UTC
    bool        hasTz        = false;
    bool        active       = false; // presence
    bool        bot          = false;
    bool        admin        = false;
    bool        owner        = false;
    bool        dnd          = false;
    // Interned from a reference (mention, reaction) before the roster knew
    // them; a later addUser() fills the record in place.
    bool        placeholder  = false;
    // Agent sessions: there, yet not reachable from here (a terminal drives
    // it, or it waits on an approval) — the yellow dot.
    bool        unavailable  = false;
    // Deactivated, or a Slack Connect stranger (conversations.open rejects
    // them): never offered as someone to message (Find a channel's People).
    bool        deleted = false, stranger = false;
    bool        vip = false; // viewer's own VIP list, not a fact about this user

    // What the UI shows: the display name, else the handle, else the id.
    std::string_view label() const;
    // An @mention inside message text: the profile name whatever
    // realNames() says (as Slack draws it), else label().
    std::string_view mentionLabel() const;
    // displayName from realName / profileName (no-op while both are empty):
    // full names first, or the profile name first; the handle last.
    void             resolveName(bool realNames);
};

enum class ConvKind : uint8_t { Channel, Private, Dm, Group };

// Which new messages notify ("Notify you about…"); `muted` is separate
// and silences everything, the badge included. Default follows the global
// setting; an explicit All overrides a global "Just mentions". The values are
// persisted (workspace cache, Claude Code teammates): 0 is what caches written
// before Default existed stored for an untouched conversation.
enum class NotifyLevel : uint8_t { Default, Mentions, Nothing, All };

struct Reaction {
    std::string          name;      // shortcode, may carry "::skin-tone-N"
    uint32_t             count = 0; // can exceed users.size() (Slack truncates the list)
    std::vector<UserRef> users;
    bool                 operator==(const Reaction &) const; // store.cpp (all equality is)
};

// Adds / removes `user`'s reaction `name` in `reactions`, the count kept in
// step (store.cpp; the Store's messages and copies outside it alike).
// False: nothing to change (already so).
bool setReaction(std::vector<Reaction> &reactions, std::string_view name, UserRef user, bool on);

struct File {
    std::string id;
    std::string name;
    std::string mime;       // "image/png"
    std::string prettyType; // "PNG", "PDF", "Plain text"
    std::string path;       // local path or URL of the content (an image's: a thumbnail)
    // The original upload when `path` is something else (Slack: an image's
    // thumbnail, a voice clip's AAC transcode): what Download, Copy full
    // image and Forward fetch. "" = path is the original.
    std::string original;
    std::string permalink;     // the file's page (Slack), what "Copy link to file" copies
    std::string subtype;       // "slack_audio" for voice clips
    std::string transcript;    // voice clips: Slack's preview line
    std::string transcriptVtt; // …and its WebVTT (an auth download); "" = none
    // A non-image file's prerendered picture (a PDF's first page, Slack's
    // thumb_pdf): shown and opened like an image; or a video's still
    // (thumb_video). width/height are its size.
    std::string thumb;
    // Slack's display title (canvas emoji and mentions kept); "" = the name.
    std::string title;
    // A file kept elsewhere (a Google Doc, a Dropbox file): its own page
    // there, which opening it goes to instead of the permalink. "" = none.
    std::string external;
    int64_t     size  = 0;
    int32_t     width = 0, height = 0; // images, thumb
    int64_t     durationMs = 0;        // audio / video

    bool isImage() const { return mime.compare(0, 6, "image/") == 0 && width > 0; }
    // A GIF or WebP by its type: a backend's file URL (Mattermost's
    // /api/v4/files/{id}) may have no extension to go by.
    bool isAnimatable() const { return isImage() && (mime == "image/gif" || mime == "image/webp"); }
    bool isAudio() const { return mime.compare(0, 6, "audio/") == 0 || subtype == "slack_audio"; }
    bool isPdf() const { return mime == "application/pdf"; }
    // A picture to show inline (an image, a PDF's page).
    bool hasPreview() const { return isImage() || (isPdf() && !thumb.empty() && width > 0); }
    // Slack canvases (quip docs): a preview card, opened in the canvas viewer.
    bool isCanvas() const { return mime == "application/vnd.slack-docs"; }
    bool isHtml() const;
    const std::string &source() const { return original.empty() ? path : original; }
    bool               operator==(const File &) const;
    // What opening the file in the browser goes to: its page where it is
    // kept, else its Slack page, else the content.
    const std::string &webUrl() const {
        return !external.empty() ? external : !permalink.empty() ? permalink : path;
    }
    // A video with its still: shown with a play badge, opened as the file.
    bool hasPoster() const {
        return mime.compare(0, 6, "video/") == 0 && !isAudio() && !thumb.empty() && width > 0 &&
               height > 0;
    }
};

struct AttachmentField {
    std::string title;
    std::string value; // mrkdwn
    bool        operator==(const AttachmentField &) const;
};

// A Block Kit block drawn as a structure rather than as text: kept only for messages and
// attachments whose blocks have a header, divider, image or table; everything else is mrkdwn in
// `text`.
struct Block {
    enum class Kind : uint8_t { Text, Header, Divider, Image, Table };
    Kind                                  kind = Kind::Text;
    std::string                           text;  // Text/Header: mrkdwn; Image: its title
    std::string                           image; // Image: URL or path
    std::string                           alt;   // Image: alt text (shown without a URL)
    int32_t                               width = 0, height = 0;
    std::vector<std::vector<std::string>> rows; // Table: mrkdwn cells, row 0 the header
    bool                                  operator==(const Block &) const;
};

// Legacy attachments and link previews (unfurls): Slack sends both as
// "attachments"; linkPreview picks the compact card.
struct Attachment {
    std::string                  color; // "#3FCB8E" (the side bar)
    std::string                  pretext, author, title, link;
    std::string                  text; // mrkdwn
    std::string                  service, favicon, footer;
    std::string                  image; // local path or URL
    int32_t                      imageWidth = 0, imageHeight = 0;
    std::vector<AttachmentField> fields;
    bool                         linkPreview = false;
    // A shared message (Slack's is_msg_unfurl): author, text and files are
    // the quoted message's; drawn as a card with "Posted in #channel".
    bool                         msgUnfurl   = false;
    bool                         app         = false; // the quoted author is an app (APP tag)
    int32_t                      id          = 0;     // Slack's positional id (1-based; 0 = none)
    std::string                  authorIcon;          // the quoted author's avatar
    std::string                  channel;             // where the quoted message lives
    Ts                           ts = 0;              // the quoted message's time
    std::vector<Block>           blocks;              // structural blocks (see Block)
    std::vector<File>            files;               // the quoted message's files
    bool                         operator==(const Attachment &) const;

#ifdef MSGA_MULTIBACKEND
    // Where the quoted message lives as its service named it ("#town-square"),
    // for a channel this workspace doesn't have (Mattermost: another team's on
    // the server). Not in the disk cache: only Mattermost sets it, whose
    // messages aren't kept there.
    std::string place;
#endif
};

// A button under a message (Claude Code's permission question: its options);
// pressing one is Backend::pressButton.
struct Button {
    enum class Style : uint8_t { Default, Primary, Danger };
    std::string id;    // what the backend is told (Slack: the action_id; "" = a legacy
                       // attachment button, which no third-party client can press)
    std::string label; // shown
    Style       style = Style::Default;
    // Slack's Block Kit buttons: a link button opens `url` instead of being
    // pressed; the others are pressed with their block and value.
    std::string url, blockId, value;
    // The attachment it belongs to, 1-based (drawn in that card, as Slack
    // does); 0 = the message's own; -1 = its call card's (Call).
    int32_t     attachment = 0;
    bool        operator==(const Button &) const;
};

// A huddle_thread message's summary: who was in it and
// for how long, from its room.
struct Huddle {
    std::vector<UserRef> attendees; // live: the participants; ended: everyone who was
    int64_t              startSec = 0, endSec = 0;
    bool                 ended = false;
    bool                 operator==(const Huddle &) const;
};

// A Calls API call (Zoom's "/zoom", …), drawn as Slack's call card; its
// Join is a link Button with attachment -1 (drawn in the card).
struct Call {
    std::string          id; // call_id; "" = no call
    // Each may be missing (another Calls provider than Zoom): the card leaves
    // its part out ("Call" for no name).
    std::string          name, displayId, icon;
    std::vector<UserRef> people; // live: in it now; ended: everyone who was
    int64_t              startSec = 0, endSec = 0;
    bool                 ended       = false;
    bool                 peopleKnown = false; // the call said who (else no "Waiting…")
    bool                 operator==(const Call &) const;
};

// The parts most messages don't have.
struct MessageExtras {
    std::string             subtype; // "bot_message", "channel_join", …
    std::string             botName, botAvatar;
    std::vector<File>       files;
    std::vector<Attachment> attachments;
    std::vector<Button>     buttons;
    std::vector<Block>      blocks; // drawn instead of `text` when present (see Block)
    std::string             botId;  // Slack: the posting app's bot id (a button press names it)
    Huddle                  huddle; // subtype "huddle_thread": its room's summary
    Call                    call;   // a call block's call
    // A thread reply also sent to the channel (subtype "thread_broadcast"),
    // in the channel's list: its thread's root ("Replied to a thread: …").
    Ts                      broadcastRoot = 0;
    // subtype "channel_join": who added them, when it wasn't their own doing
    // ("X was added to #channel by Y" instead of the raw join text).
    UserRef                 inviter       = kNoUser;

    // Out of line (store.cpp): the implicit ones would inline a dozen string
    // and vector destructors into every function that drops a message.
    MessageExtras();
    MessageExtras(const MessageExtras &);
    ~MessageExtras();
    bool operator==(const MessageExtras &) const;
};

struct Message {
    Ts                    ts          = 0;
    Ts                    threadTs    = 0; // replies: the root's ts; 0 on top-level messages
    Ts                    latestReply = 0; // roots: newest reply
    UserRef               user        = kNoUser;
    UserRef               pinnedBy    = kNoUser; // "Pinned by …" (kNoUser: unknown)
    uint32_t              replyCount  = 0;       // roots
    std::string           text;                  // raw mrkdwn, exactly as sent
    bool                  edited  = false;
    bool                  pinned  = false;
    bool                  saved   = false; // in my "Save for later" list
    bool                  pending = false; // optimistic local copy while a send is in flight
    std::vector<UserRef>  replyUsers;      // roots: up to 5 participants
    std::vector<Reaction> reactions;
    std::unique_ptr<MessageExtras> extra;

    bool                           isReply() const { return threadTs != 0 && threadTs != ts; }
    bool                           isHuddle() const; // subtype huddle_thread (extra->huddle)
    MessageExtras                 &extras();         // creates on first use
    const std::string             &subtype() const;
    const std::vector<File>       &files() const;
    const std::vector<Attachment> &attachments() const;

    // Special members out of line for size (see MessageExtras).
    Message();
    Message(Message &&) noexcept;
    Message &operator=(Message &&) noexcept;
    ~Message();
    Message clone() const; // deep copy (messages are move-only to avoid accidental copies)
    // Every field and part equal (a refetched page's unchanged messages).
    bool    operator==(const Message &) const;
};

struct Thread {
    Ts                       root = 0;
    std::vector<Message>     replies; // oldest first
    // The root itself when Conversation::messages doesn't hold it (older than
    // the loaded history): conversations.replies brings it with the replies.
    // Never in `messages` -- that would leave a gap in the history list.
    std::unique_ptr<Message> detachedRoot;
};

// A new metadata field also goes into store.cpp's sameMeta (addConversation
// emits Meta only when one of them changed).
// A workflow a conversation offers (Slack's Workflow Builder). The featured
// ones (Conversation::featuredWorkflows) take the composer's place as start
// buttons; they and the bookmarked ones list under the header's Workflows tab.
struct WorkflowLink {
    std::string trigger; // what starts it ("Ft0…")
    std::string title;
    std::string description; // "" while not looked up (Backend::lookUpWorkflow)
    bool        operator==(const WorkflowLink &) const = default;
};

struct Conversation {
    std::string               id;
    std::string               name; // channel name without '#'; DMs: the peer's handle
    // What the channel is about, as the service has it (Backend::about): what
    // is on now (Slack's topic, Mattermost's header; an agent session's
    // folder), and what it is for.
    std::string               topic, purpose;
    ConvKind                  kind   = ConvKind::Channel;
    UserRef                   dmUser = kNoUser; // Dm peer
    std::vector<UserRef>      members;          // Group participants (me included)
    uint32_t                  memberCount = 0;
    uint32_t                  unread      = 0; // top-level messages after lastRead, not mine
    uint32_t                  mentions    = 0; // of those, the ones that mention me
    Ts                        lastRead    = 0;
    Ts                        latest      = 0;
    bool                      starred     = false;
    bool                      muted       = false;
    bool                      member      = true; // channels: joined; DMs: open (not closed)
    bool                      extShared = false; // a Slack Connect channel, shared with another org
    NotifyLevel               notify    = NotifyLevel::Default;
    std::string               canvasTitle; // non-empty: the channel has a canvas
    std::string               canvasId;    // its file ("F0123"); "" while unknown or none
    std::string               localName;   // "Name conversation…": only this client shows it
    // Workflows started from buttons in the composer's place (Slack's
    // featured workflows), in the service's order.
    std::vector<WorkflowLink> featuredWorkflows;
    // Why nobody can write here ("This session is running in a terminal…"):
    // the composer shows it instead of taking text. "" = writable.
    std::string               readOnly;
    // A live huddle (Capabilities::huddles): its link (Slack's huddle_link,
    // "" = unknown) and who is in it (or only its host before anyone joined).
    bool                      huddleActive = false;
    std::string               huddleLink;
    std::vector<UserRef>      huddleParticipants;

    std::vector<Message> messages;             // top-level, oldest first, unique ts
    std::vector<Thread>  threads;              // loaded threads, any order
    bool                 hasMoreBefore = true; // older history exists on the server

    bool        isDirect() const { return kind == ConvKind::Dm || kind == ConvKind::Group; }
    // Its last activity: the later of the newest message and my read mark.
    Ts          activity() const { return latest > lastRead ? latest : lastRead; }
    // The one rule for notifications and badge
    // colours: muted is Nothing, Default is `fallback` (the global level).
    NotifyLevel effectiveNotify(NotifyLevel fallback) const {
        return muted ? NotifyLevel::Nothing : notify == NotifyLevel::Default ? fallback : notify;
    }
};

// Someone typing right now (typing events are transient; see Store::setTyping).
struct Typing {
    UserRef user    = kNoUser;
    Ts      thread  = 0;
    // An agent at work: "thinking (1m 5s)" counted from here (epoch ms);
    // 0 = plain typing.
    int64_t sinceMs = 0;
};

// A conversation's bookmark (the header's Bookmarks tab): a link the
// conversation keeps, with its title. Kept out of the Store: the shell asks
// for them as a conversation opens.
struct Bookmark {
    std::string id;
    std::string title; // "" = the link is the title
    std::string link;
    std::string emoji;   // ":rocket:" or ""
    std::string iconUrl; // the site's icon, or ""
    // A bookmarked workflow (Slack's shortcut bookmarks): what starts it
    // ("Ft0…"). Listed under the header's Workflows tab, not Bookmarks.
    std::string workflow;
    bool        operator==(const Bookmark &) const = default;
};

// What a form field holds: typed in, picked, or chosen.
struct FormAnswer {
    // Text, Paragraph and Number: as typed; Date "2026-11-27"; Time "14:05";
    // DateTime the epoch seconds as digits. "" = none.
    std::string              text;
    std::vector<std::string> ids;    // People / Channels: user or conversation ids
    std::vector<uint32_t>    chosen; // Checkboxes / Radio / Select: option indexes
    bool                     empty() const { return text.empty() && ids.empty() && chosen.empty(); }
    bool                     operator==(const FormAnswer &) const = default;
};

// One part of a form a service shows (a Slack modal: a workflow's "Collect
// info in a form" step): a field to fill in, or text between the fields.
struct FormField {
    enum class Kind : uint8_t {
        Text,      // one line (also an email or URL field)
        Paragraph, // several lines
        Number,
        People,     // one or several people
        Channels,   // one or several conversations
        Checkboxes, // any number of the options
        Radio,      // one of the options, all shown
        Select,     // one (multi: several) of the options, from a list
        Date,
        Time,
        DateTime,
        Note,       // no input: `label` is text to read (mrkdwn)
        Unsupported // an input this app can't fill in (a file upload, …)
    };
    struct Option {
        std::string text; // shown
        std::string raw;  // the service's option, JSON, given back as it came
        bool        operator==(const Option &) const = default;
    };
    Kind                kind = Kind::Unsupported;
    // The service's names for it (Slack: block_id, action_id, the element's
    // type): what the answer goes back under.
    std::string         blockId, actionId, type;
    std::string         label, hint, placeholder;
    bool                optional  = false;
    bool                multi     = false;            // People, Channels, Select: several
    bool                decimal   = false;            // Number: a fraction is allowed
    int32_t             minLength = 0, maxLength = 0; // Text, Paragraph; 0 = no limit
    std::vector<Option> options;
    FormAnswer          initial; // filled in already
    bool                operator==(const FormField &) const = default;
};

// A form, open until submitted or closed (Backend::submitForm / closeForm).
struct Form {
    std::string            id;                   // the service's (a Slack view id); "" = no form
    std::string            title, submit, close; // submit/close: the buttons' labels
    std::vector<FormField> fields;
    // Where the conversation it was started from can be opened in the
    // service's own app (a field it can't fill in): "" = nowhere.
    std::string            fallbackUrl;
    bool                   operator==(const Form &) const = default;
};

// A file shared in a conversation (the header's Files tab).
struct SharedFile {
    File    file;
    UserRef user    = kNoUser; // who shared it
    int64_t created = 0;       // epoch secs
};

// A long job an agent session runs on the side: a command it started in the
// background, or a job it reports on itself (`msga --claude-status`); or a
// send with files going up (UploadJobs). Shown in the conversation header
// while it runs, and briefly once it ended.
struct BackgroundJob {
    enum class State : uint8_t { Running, Done, Failed, Stopped };
    std::string id;             // stable for its life (a task id, or "report:<name>")
    std::string name;           // short: "fuzz-checkout", "npm test"
    std::string command;        // its command line; "" for a report; an upload's files
    std::string line;           // its latest output line, or the report's text
    std::string ratio;          // "6200/10000" when the line or report said so
    float       progress  = -1; // 0…1; < 0 = not known
    int64_t     startedMs = 0;  // epoch ms
    int64_t     endedMs   = 0;  // epoch ms, once it ended
    State       state     = State::Running;
    int         exitCode  = 0;  // Failed: what it exited with
    std::string error;          // Failed: why, in words (instead of the exit code)
    bool        report = false; // the agent's own report, not a command
    bool        upload = false; // a send's files going up, not an agent's job
    bool        operator==(const BackgroundJob &) const = default;
};

} // namespace model
