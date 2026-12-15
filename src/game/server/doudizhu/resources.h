#ifndef GAME_SERVER_DOUDIZHU_RESOURCES_H
#define GAME_SERVER_DOUDIZHU_RESOURCES_H

#include <engine/shared/protocol.h>
#include "localization.h"

namespace doudizhu
{
// Skins the table draws with, in the order the resource room lists them. The
// list is the manifest of what a client has to have in `data/skins` before it
// sits down: every card face, the card back, the fully transparent skin used
// for the seat identity labels, the empty button frame and one labelled button
// per action the table can offer.
//
// 54 card faces (52 suited cards plus both jokers), the card back, the
// transparent label skin, the empty button frame, two shared throwable item
// skins and 25 labelled buttons in English plus their 25 Chinese counterparts.
// 109 entries, every name unique and within MAX_SKIN_LENGTH.
constexpr int RESOURCE_SKIN_COUNT = 109;

// Number of card faces at the head of the list: 52 suited cards, then the two
// jokers. The resource room draws them as a block so the deck reads as a deck.
constexpr int RESOURCE_CARD_FACES = 54;
constexpr int RESOURCE_SUITED_CARDS = 52;

// Number of labelled buttons at the tail of the list. The empty frame sits
// right before them, so a client can show what a button looks like without a
// label.
constexpr int RESOURCE_LABELLED_BUTTONS = 25;
// Index of the card back, the transparent label skin, the empty button frame,
// the two shared item skins and the first labelled button. Kept as named
// constants because the projection groups the grid by them and the tests assert
// the grouping.
constexpr int RESOURCE_BACK_INDEX = RESOURCE_CARD_FACES;
constexpr int RESOURCE_TRANSPARENT_INDEX = RESOURCE_BACK_INDEX + 1;
constexpr int RESOURCE_EMPTY_BUTTON_INDEX = RESOURCE_TRANSPARENT_INDEX + 1;
// Shared throwable item skins: egg and tomato. They are language neutral like
// the cards and sit between the empty button frame and the labelled buttons.
constexpr int RESOURCE_ITEM_COUNT = 2;
constexpr int RESOURCE_ITEM_EGG_INDEX = RESOURCE_EMPTY_BUTTON_INDEX + 1;
constexpr int RESOURCE_ITEM_TOMATO_INDEX = RESOURCE_ITEM_EGG_INDEX + 1;
constexpr int RESOURCE_FIRST_LABELLED_BUTTON = RESOURCE_ITEM_TOMATO_INDEX + 1;
constexpr int RESOURCE_FIRST_ZH_LABELLED_BUTTON = RESOURCE_FIRST_LABELLED_BUTTON + RESOURCE_LABELLED_BUTTONS;
static_assert(RESOURCE_FIRST_ZH_LABELLED_BUTTON + RESOURCE_LABELLED_BUTTONS == RESOURCE_SKIN_COUNT,
	"one English and one Chinese labelled button per action");
static_assert(RESOURCE_ITEM_EGG_INDEX == RESOURCE_EMPTY_BUTTON_INDEX + 1, "egg skin follows the empty button frame");
static_assert(RESOURCE_ITEM_TOMATO_INDEX == RESOURCE_ITEM_EGG_INDEX + 1, "tomato skin follows the egg skin");

// Number of skins a client loads in one room: the 59 language-neutral skins
// (54 card faces, card back, transparent label skin, empty button frame, two
// item skins) plus the 25 labelled buttons of the viewer's language. The other
// language's 25 buttons stay published for clients that choose that language,
// but are not projected or waited on for this viewer.
constexpr int RESOURCE_LANGUAGE_SKIN_COUNT = RESOURCE_FIRST_LABELLED_BUTTON + RESOURCE_LABELLED_BUTTONS;
static_assert(RESOURCE_LANGUAGE_SKIN_COUNT == 84, "54 cards + back + transparent + empty button + 2 item skins + 25 localized buttons");

// Server ticks between two resource entries becoming visible. The whole list is
// shown item by item instead of appearing at once, so a client that is still
// loading the skin files has time to finish before the last entry is drawn.
// 6 ticks per entry spreads 80 entries over about 9.8 seconds: long enough
// that the reveal reads as loading rather than as a single frame, which is what
// the room is for.
constexpr int RESOURCE_REVEAL_STEP_TICKS = 6;
// Ticks an entry needs to fly from the deck to its grid cell. The entry is
// already visible while it travels, so the count that is visible and the count
// that has settled differ by this window. It is twice the reveal step so the
// flight of one entry still overlaps the reveal of the next, which keeps the
// list moving instead of pulsing in waves.
constexpr int RESOURCE_ENTRY_FLIGHT_TICKS = 16;

// Skin name of one resource entry, or "" for an index outside the list. The
// returned pointer has static lifetime.
const char *ResourceSkinName(int Index);
// Skin name visible to a viewer of Language at compact resource-room index
// Index in [0, RESOURCE_LANGUAGE_SKIN_COUNT): the shared head followed by the
// 25 labelled buttons of that language, or "" outside the range.
const char *ResourceSkinNameForLanguage(ELanguage Language, int Index);
// Index of a skin name in the list, or -1 when the name is not a resource.
int ResourceSkinIndex(const char *pName);
// Short label of a labelled button entry, for logging and tests, or "" when
// the entry is not a labelled button.
const char *ResourceButtonLabel(int Index);
// Skin name of an action button in the viewer's language: the English skin
// `ddz1_button_<label>` or its Chinese counterpart `ddz1_button_zh_<label>`.
void FormatButtonSkinName(ELanguage Language, const char *pLabel, char *pOut, int OutSize);

// The two skin download bases a client is told to use, resolved from the
// configuration once so every message that mentions them agrees. A base is only
// marked present when a non-empty value was configured or derived; the caller
// decides what to show when one is absent.
struct CSkinDownloadUrls
{
	char m_aBase[320] = "";
	char m_aCommunity[320] = "";
	bool m_HasBase = false;
	bool m_HasCommunity = false;
};

// Normalizes the configured official and community skin download bases for the
// client commands `cl_skin_download_url` and `cl_skin_community_download_url`.
// The client glues the file name onto the base verbatim, so a present base always
// ends in `/`. When the community base is empty while the plain one is set, it
// falls back to `<base>community/`: the shipped site publishes the card faces in
// both directories, and a configuration written before the community base was
// configurable keeps working without a migration.
CSkinDownloadUrls ResolveSkinDownloadUrls(const char *pBaseUrl, const char *pCommunityUrl);

enum class EResourcePhase : unsigned char
{
	// The client is in the resource room and has not pressed LOAD yet.
	PENDING = 0,
	// LOAD was pressed; entries appear one after another.
	LOADING,
	// Every entry has settled. The room offers its VERIFY button, which opens the
	// card code room; nothing moves the client automatically.
	READY,
	// The client is answering the card code. The lobby entry is confirmed only
	// after a correct answer, so this phase is the only gate between the
	// resource list and the lobby.
	VERIFYING,
	// The client answered the code and is in the lobby. Kept distinct from READY
	// so the flow can tell "loaded" from "already confirmed".
	ENTERED,
};

// Per connection loading state. The room is a view, not a seat: a client in it
// keeps its real client id and only its own snapshot changes. Keeping this free
// of the game context makes the timing unit testable.
class CResourceRoom
{
public:
	// True until the client enters the lobby. READY alone deliberately keeps the
	// client in the room, so the reveal ends on a visible list rather than by
	// teleporting the player away; VERIFYING keeps it in the code room.
	bool InRoom(int ClientId) const;
	// True once every entry has settled, including after lobby entry.
	bool IsReady(int ClientId) const;
	// True after the explicit confirmation. The distinction matters to the
	// flow: a READY client is still in the room and sees JOIN, an ENTERED one
	// is in the lobby.
	bool HasEnteredLobby(int ClientId) const;
	// True while the client answers the card code. It keeps the client out of
	// the lobby even though the list itself is complete.
	bool IsVerifying(int ClientId) const;
	EResourcePhase Phase(int ClientId) const;

	// Starts the reveal. Returns true only on the transition, so the caller can
	// log it once. A second press, or a press from a ready client, does
	// nothing: the list can neither be restarted nor skipped.
	bool StartLoading(int ClientId, int Tick);
	// Moves the clock forward: promotes LOADING to READY after the last entry
	// has settled. Returns true on the transition to READY.
	bool Tick(int ClientId, int Tick);
	// The explicit confirmation of the lobby entry. Only VERIFYING can confirm,
	// so the card code has to be answered first and the reveal cannot be skipped.
	bool ConfirmLobbyEntry(int ClientId);
	// Opens the card code room. Only a READY client can start it, and it never
	// enters the lobby by itself: ConfirmLobbyEntry does that after a correct
	// answer. A client already verifying cannot start a second round.
	bool StartVerification(int ClientId);
	// Marks a client ready and already in the lobby, without the animation and
	// without a confirmation. Used when the resource room is disabled.
	bool ForceReady(int ClientId);

	// Number of entries that may be projected right now. A client that has not
	// pressed LOAD yet sees the empty wall.
	int VisibleCount(int ClientId, int Tick) const;
	// Entries whose flight has not finished yet, so the projection can start
	// them at the deck. Every entry with a lower index is settled.
	int SettledCount(int ClientId, int Tick) const;
	// Server tick the reveal started at, or -1 while PENDING.
	int LoadingStartTick(int ClientId) const;
	// Skin address reminder pacing. A client that has not pressed LOAD yet needs
	// the `cl_skin_download_url` instruction, and the room repeats it every ten
	// seconds instead of broadcasting it. The first eligible call returns true
	// immediately; later ones only once the interval has passed. The next due tick
	// is advanced by the call itself, so a caller that asks on every server tick
	// still sends exactly one message per interval.
	//
	// The reminder stops as soon as LOAD is pressed: only PENDING is reminded, so
	// the phase itself is the stop condition and no separate bookkeeping can leave
	// a timer armed for a client that has already started loading.
	bool ShouldSendSkinReminder(int ClientId, int Tick, int TickSpeed);
	// Disarms the reminder of one connection, so the next one that is handed the
	// same client id starts with its own message instead of inheriting a due tick.
	void ResetSkinReminder(int ClientId);
	// Ticks between two reminders at a given tick speed.
	static int SkinReminderInterval(int TickSpeed) { return TickSpeed > 0 ? 10 * TickSpeed : 0; }

	void Clear(int ClientId);
	void ClearAll();

private:
	EResourcePhase m_aPhase[MAX_CLIENTS] = {};
	int m_aLoadingStartTick[MAX_CLIENTS] = {};
	// Server tick the next reminder is due at. The zero initialisation of the array
	// is exactly the "due now" state, so a fresh connection is never missed and a
	// cleared connection is eligible again without extra bookkeeping.
	int m_aNextSkinReminderTick[MAX_CLIENTS] = {};

	// Tick at which entry Index becomes visible.
	int EntryTick(int StartTick, int Index) const { return StartTick + Index * RESOURCE_REVEAL_STEP_TICKS; }
};

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_RESOURCES_H
