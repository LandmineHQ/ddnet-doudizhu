#ifndef GAME_SERVER_DOUDIZHU_RESOURCES_H
#define GAME_SERVER_DOUDIZHU_RESOURCES_H

#include <engine/shared/protocol.h>

namespace doudizhu
{
// Skins the table draws with, in the order the resource room lists them. The
// list is the manifest of what a client has to have in `data/skins` before it
// sits down: every card face, the card back, the empty button frame and one
// labelled button per action the table can offer.
//
// 54 card faces (52 suited cards plus both jokers), the card back, the empty
// button frame and 20 labelled buttons. 76 entries, every name unique and
// within MAX_SKIN_LENGTH.
constexpr int RESOURCE_SKIN_COUNT = 76;

// Number of card faces at the head of the list: 52 suited cards, then the two
// jokers. The resource room draws them as a block so the deck reads as a deck.
constexpr int RESOURCE_CARD_FACES = 54;
constexpr int RESOURCE_SUITED_CARDS = 52;

// Number of labelled buttons at the tail of the list. The empty frame sits
// right before them, so a client can show what a button looks like without a
// label.
constexpr int RESOURCE_LABELLED_BUTTONS = 20;
// Index of the card back, the empty button frame and the first labelled
// button. Kept as named constants because the projection groups the grid by
// them and the tests assert the grouping.
constexpr int RESOURCE_BACK_INDEX = RESOURCE_CARD_FACES;
constexpr int RESOURCE_EMPTY_BUTTON_INDEX = RESOURCE_BACK_INDEX + 1;
constexpr int RESOURCE_FIRST_LABELLED_BUTTON = RESOURCE_EMPTY_BUTTON_INDEX + 1;

// Server ticks between two resource entries becoming visible. The whole list is
// shown item by item instead of appearing at once, so a client that is still
// loading the skin files has time to finish before the last entry is drawn.
constexpr int RESOURCE_REVEAL_STEP_TICKS = 2;
// Ticks an entry needs to fly from the deck to its grid cell. The entry is
// already visible while it travels, so the count that is visible and the count
// that has settled differ by this window.
constexpr int RESOURCE_ENTRY_FLIGHT_TICKS = 8;

// Skin name of one resource entry, or "" for an index outside the list. The
// returned pointer has static lifetime.
const char *ResourceSkinName(int Index);
// Index of a skin name in the list, or -1 when the name is not a resource.
int ResourceSkinIndex(const char *pName);
// Short label of a labelled button entry, for logging and tests, or "" when
// the entry is not a labelled button.
const char *ResourceButtonLabel(int Index);

enum class EResourcePhase : unsigned char
{
	// The client is in the resource room and has not pressed LOAD yet.
	PENDING = 0,
	// LOAD was pressed; entries appear one after another.
	LOADING,
	// Every entry has settled. The controller moves the client to the lobby.
	READY,
};

// Per connection loading state. The room is a view, not a seat: a client in it
// keeps its real client id and only its own snapshot changes. Keeping this free
// of the game context makes the timing unit testable.
class CResourceRoom
{
public:
	// True while the client still has to press LOAD or is watching the list
	// fill up. False for a client that finished loading, and for an id that
	// holds no player.
	bool InRoom(int ClientId) const;
	// True once every entry has settled. A ready client may enter the lobby.
	bool IsReady(int ClientId) const;
	EResourcePhase Phase(int ClientId) const;

	// Starts the reveal. Returns true only on the transition, so the caller can
	// log it once. A second press, or a press from a ready client, does
	// nothing: the list can neither be restarted nor skipped.
	bool StartLoading(int ClientId, int Tick);
	// Moves the clock forward: promotes LOADING to READY after the last entry
	// has settled. Returns true on the transition to READY.
	bool Tick(int ClientId, int Tick);
	// Marks a client ready without the animation. Used when the resource room
	// is disabled by configuration and by the acceptance driver.
	bool ForceReady(int ClientId);

	// Number of entries that may be projected right now. A client that has not
	// pressed LOAD yet sees the empty wall.
	int VisibleCount(int ClientId, int Tick) const;
	// Entries whose flight has not finished yet, so the projection can start
	// them at the deck. Every entry with a lower index is settled.
	int SettledCount(int ClientId, int Tick) const;
	// Server tick the reveal started at, or -1 while PENDING.
	int LoadingStartTick(int ClientId) const;

	void Clear(int ClientId);
	void ClearAll();

private:
	EResourcePhase m_aPhase[MAX_CLIENTS] = {};
	int m_aLoadingStartTick[MAX_CLIENTS] = {};

	// Tick at which entry Index becomes visible.
	int EntryTick(int StartTick, int Index) const { return StartTick + Index * RESOURCE_REVEAL_STEP_TICKS; }
};

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_RESOURCES_H
