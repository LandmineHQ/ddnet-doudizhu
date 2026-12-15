#include "resources.h"

#include <base/str.h>

#include <algorithm>
#include <cstring>
#include <iterator>

namespace doudizhu
{
namespace
{
// The asset generator writes the card faces in the order
// `for suit in ("s", "h", "c", "d") for rank in (..., "2")` followed by the two
// jokers (tools/doudizhu/generate_assets.py, `ALL_CARD_KEYS`). The resource room
// keeps that order so the grid is a straight read of the file list, and the
// tests compare the two lists rather than trusting the order.
const char *const s_apRankKeys[] = {"3", "4", "5", "6", "7", "8", "9", "10", "j", "q", "k", "a", "2"};
const char *const s_apSuitKeys[] = {"s", "h", "c", "d"};
// One labelled button per action the table and the lobby offer. The tail of the
// list is the room flow: LOAD fills the wall, VERIFY opens the card code room,
// CONFIRM submits the code, JOIN takes a seat, SPECTATE watches, LEAVE returns
// to the lobby.
const char *const s_apButtonLabels[] = {
	"ready", "bid1", "bid2", "bid3", "nobid", "rob", "norob", "show", "noshow",
	"double", "play", "pass", "ai", "human", "skins", "join", "exit",
	"load", "spectate", "leave", "verify", "confirm", "hint", "auto", "resume"};
static_assert(std::size(s_apButtonLabels) == RESOURCE_LABELLED_BUTTONS, "one label per labelled button");
// Shared language-neutral throwable skins, in the same order the generator
// writes them into the manifest.
const char *const s_apSharedItemNames[] = {"ddz1_item_egg", "ddz1_item_tomato"};
static_assert(std::size(s_apSharedItemNames) == RESOURCE_ITEM_COUNT, "one shared item skin per item");

struct CResourceTable
{
	char m_aNames[RESOURCE_SKIN_COUNT][MAX_SKIN_LENGTH];

	CResourceTable()
	{
		int Next = 0;
		for(const char *pSuit : s_apSuitKeys)
		{
			for(const char *pRank : s_apRankKeys)
			{
				str_format(m_aNames[Next++], MAX_SKIN_LENGTH, "ddz1_%s%s", pRank, pSuit);
			}
		}
		str_copy(m_aNames[Next++], "ddz1_jb", MAX_SKIN_LENGTH);
		str_copy(m_aNames[Next++], "ddz1_jr", MAX_SKIN_LENGTH);
		str_copy(m_aNames[Next++], "ddz1_back", MAX_SKIN_LENGTH);
		str_copy(m_aNames[Next++], "ddz1_transparent", MAX_SKIN_LENGTH);
		str_copy(m_aNames[Next++], "ddz1_button", MAX_SKIN_LENGTH);
		for(const char *pItem : s_apSharedItemNames)
		{
			str_copy(m_aNames[Next++], pItem, MAX_SKIN_LENGTH);
		}
		for(const char *pLabel : s_apButtonLabels)
		{
			str_format(m_aNames[Next++], MAX_SKIN_LENGTH, "ddz1_button_%s", pLabel);
		}
		for(const char *pLabel : s_apButtonLabels)
		{
			str_format(m_aNames[Next++], MAX_SKIN_LENGTH, "ddz1_button_zh_%s", pLabel);
		}
	}
};

const CResourceTable &Table()
{
	static const CResourceTable s_Table;
	return s_Table;
}

bool InRange(int ClientId)
{
	return ClientId >= 0 && ClientId < MAX_CLIENTS;
}
} // namespace

const char *ResourceSkinName(int Index)
{
	if(Index < 0 || Index >= RESOURCE_SKIN_COUNT)
		return "";
	return Table().m_aNames[Index];
}

const char *ResourceSkinNameForLanguage(ELanguage Language, int Index)
{
	if(Index < 0 || Index >= RESOURCE_LANGUAGE_SKIN_COUNT)
		return "";
	if(Index < RESOURCE_FIRST_LABELLED_BUTTON)
		return Table().m_aNames[Index];
	const int Offset = Index - RESOURCE_FIRST_LABELLED_BUTTON;
	const int TableIndex = (Language == ELanguage::ZH ? RESOURCE_FIRST_ZH_LABELLED_BUTTON : RESOURCE_FIRST_LABELLED_BUTTON) + Offset;
	return Table().m_aNames[TableIndex];
}

int ResourceSkinIndex(const char *pName)
{
	if(pName == nullptr || pName[0] == '\0')
		return -1;
	for(int Index = 0; Index < RESOURCE_SKIN_COUNT; Index++)
	{
		if(str_comp(Table().m_aNames[Index], pName) == 0)
			return Index;
	}
	return -1;
}

const char *ResourceButtonLabel(int Index)
{
	const int LabelIndex = Index < RESOURCE_FIRST_ZH_LABELLED_BUTTON ? Index - RESOURCE_FIRST_LABELLED_BUTTON :
																		  Index - RESOURCE_FIRST_ZH_LABELLED_BUTTON;
	if(LabelIndex < 0 || LabelIndex >= RESOURCE_LABELLED_BUTTONS)
		return "";
	return s_apButtonLabels[LabelIndex];
}

void FormatButtonSkinName(ELanguage Language, const char *pLabel, char *pOut, int OutSize)
{
	char aLowered[32];
	const char *pSource = pLabel != nullptr ? pLabel : "?";
	str_copy(aLowered, pSource, sizeof(aLowered));
	for(char *pChar = aLowered; *pChar != '\0'; pChar++)
	{
		if(*pChar >= 'A' && *pChar <= 'Z')
			*pChar = static_cast<char>(*pChar - 'A' + 'a');
	}
	if(Language == ELanguage::ZH)
		str_format(pOut, OutSize, "ddz1_button_zh_%s", aLowered);
	else
		str_format(pOut, OutSize, "ddz1_button_%s", aLowered);
}

namespace
{
// Copies a configured base into the destination and makes sure it ends in `/`,
// because the client appends the file name without adding a separator. Returns
// false for an empty or missing value, which leaves the destination empty.
bool NormalizeBaseUrl(const char *pUrl, char *pOut, int OutSize)
{
	pOut[0] = '\0';
	if(pUrl == nullptr || pUrl[0] == '\0')
		return false;
	str_copy(pOut, pUrl, OutSize);
	const int Length = str_length(pOut);
	if(Length > 0 && pOut[Length - 1] != '/')
		str_append(pOut, "/", OutSize);
	return true;
}
} // namespace

CSkinDownloadUrls ResolveSkinDownloadUrls(const char *pBaseUrl, const char *pCommunityUrl)
{
	CSkinDownloadUrls Result;
	Result.m_HasBase = NormalizeBaseUrl(pBaseUrl, Result.m_aBase, sizeof(Result.m_aBase));
	Result.m_HasCommunity = NormalizeBaseUrl(pCommunityUrl, Result.m_aCommunity, sizeof(Result.m_aCommunity));
	// The community base used to be derived from the plain one, and a configuration
	// written for that behaviour only sets the plain base. Deriving it here keeps
	// such a deployment working, and it matches how the site publishes the files:
	// the same card faces sit under `skins/` and `skins/community/`.
	if(!Result.m_HasCommunity && Result.m_HasBase)
	{
		str_format(Result.m_aCommunity, sizeof(Result.m_aCommunity), "%scommunity/", Result.m_aBase);
		Result.m_HasCommunity = true;
	}
	return Result;
}

bool CResourceRoom::InRoom(int ClientId) const
{
	if(!InRange(ClientId))
		return false;
	return m_aPhase[ClientId] != EResourcePhase::ENTERED;
}

bool CResourceRoom::IsReady(int ClientId) const
{
	if(!InRange(ClientId))
		return false;
	// A verifying client has finished loading: the code room is a later phase of
	// the same room, not a second load.
	return m_aPhase[ClientId] == EResourcePhase::READY || m_aPhase[ClientId] == EResourcePhase::VERIFYING ||
		m_aPhase[ClientId] == EResourcePhase::ENTERED;
}

bool CResourceRoom::IsVerifying(int ClientId) const
{
	if(!InRange(ClientId))
		return false;
	return m_aPhase[ClientId] == EResourcePhase::VERIFYING;
}

bool CResourceRoom::HasEnteredLobby(int ClientId) const
{
	if(!InRange(ClientId))
		return false;
	return m_aPhase[ClientId] == EResourcePhase::ENTERED;
}

EResourcePhase CResourceRoom::Phase(int ClientId) const
{
	if(!InRange(ClientId))
		return EResourcePhase::ENTERED;
	return m_aPhase[ClientId];
}

bool CResourceRoom::StartLoading(int ClientId, int Tick)
{
	if(!InRange(ClientId))
		return false;
	if(m_aPhase[ClientId] != EResourcePhase::PENDING)
		return false;
	m_aPhase[ClientId] = EResourcePhase::LOADING;
	m_aLoadingStartTick[ClientId] = Tick;
	return true;
}

bool CResourceRoom::Tick(int ClientId, int Tick)
{
	if(!InRange(ClientId))
		return false;
	if(m_aPhase[ClientId] != EResourcePhase::LOADING)
		return false;
	// The last entry has settled once its flight finished, so the list is
	// complete exactly when the last settle window closed.
	if(SettledCount(ClientId, Tick) < RESOURCE_LANGUAGE_SKIN_COUNT)
		return false;
	m_aPhase[ClientId] = EResourcePhase::READY;
	return true;
}

bool CResourceRoom::ConfirmLobbyEntry(int ClientId)
{
	if(!InRange(ClientId))
		return false;
	// Only a client that already answered the card code may enter the lobby.
	// READY offers the code room, not the lobby.
	if(m_aPhase[ClientId] != EResourcePhase::VERIFYING)
		return false;
	m_aPhase[ClientId] = EResourcePhase::ENTERED;
	return true;
}

bool CResourceRoom::StartVerification(int ClientId)
{
	if(!InRange(ClientId))
		return false;
	if(m_aPhase[ClientId] != EResourcePhase::READY)
		return false;
	m_aPhase[ClientId] = EResourcePhase::VERIFYING;
	return true;
}

bool CResourceRoom::ForceReady(int ClientId)
{
	if(!InRange(ClientId))
		return false;
	const bool Changed = m_aPhase[ClientId] != EResourcePhase::ENTERED;
	// Without the room there is nothing to confirm, so the connection is
	// treated as already in the lobby.
	m_aPhase[ClientId] = EResourcePhase::ENTERED;
	m_aLoadingStartTick[ClientId] = -1;
	return Changed;
}

int CResourceRoom::VisibleCount(int ClientId, int Tick) const
{
	if(!InRange(ClientId))
		return 0;
	const EResourcePhase Phase = m_aPhase[ClientId];
	if(Phase == EResourcePhase::PENDING)
		return 0;
	if(Phase == EResourcePhase::READY || Phase == EResourcePhase::VERIFYING || Phase == EResourcePhase::ENTERED)
		return RESOURCE_LANGUAGE_SKIN_COUNT;
	const int Elapsed = std::max(0, Tick - m_aLoadingStartTick[ClientId]);
	// Entry 0 appears with the press, entry 1 one step later.
	const int Revealed = Elapsed / RESOURCE_REVEAL_STEP_TICKS + 1;
	return std::min(RESOURCE_LANGUAGE_SKIN_COUNT, Revealed);
}

int CResourceRoom::SettledCount(int ClientId, int Tick) const
{
	if(!InRange(ClientId))
		return 0;
	const EResourcePhase Phase = m_aPhase[ClientId];
	if(Phase == EResourcePhase::PENDING)
		return 0;
	if(Phase == EResourcePhase::READY || Phase == EResourcePhase::VERIFYING || Phase == EResourcePhase::ENTERED)
		return RESOURCE_LANGUAGE_SKIN_COUNT;
	const int Elapsed = std::max(0, Tick - m_aLoadingStartTick[ClientId]);
	// An entry settles once it has been visible for a full flight. The subtraction
	// is clamped before the division on purpose: C++ truncates towards zero, so
	// the bare expression would round a negative difference up to 0 and report one
	// settled entry a few ticks too early.
	const int ElapsedAfterFlight = Elapsed - RESOURCE_ENTRY_FLIGHT_TICKS;
	const int Settled = ElapsedAfterFlight < 0 ? 0 : ElapsedAfterFlight / RESOURCE_REVEAL_STEP_TICKS + 1;
	return std::clamp(Settled, 0, VisibleCount(ClientId, Tick));
}

int CResourceRoom::LoadingStartTick(int ClientId) const
{
	if(!InRange(ClientId))
		return -1;
	return m_aLoadingStartTick[ClientId];
}

bool CResourceRoom::ShouldSendSkinReminder(int ClientId, int Tick, int TickSpeed)
{
	if(!InRange(ClientId))
		return false;
	// Once LOAD has been pressed the client has the instructions and the room is
	// loading, so PENDING is the only phase that still needs the reminder.
	if(m_aPhase[ClientId] != EResourcePhase::PENDING)
		return false;
	const int Interval = SkinReminderInterval(TickSpeed);
	if(Interval <= 0)
		return false;
	if(Tick < m_aNextSkinReminderTick[ClientId])
		return false;
	// Advance before returning: the caller sends on this tick and the next window
	// starts here, so asking every tick cannot produce a burst.
	m_aNextSkinReminderTick[ClientId] = Tick + Interval;
	return true;
}

void CResourceRoom::ResetSkinReminder(int ClientId)
{
	if(!InRange(ClientId))
		return;
	m_aNextSkinReminderTick[ClientId] = 0;
}

void CResourceRoom::Clear(int ClientId)
{
	if(!InRange(ClientId))
		return;
	m_aPhase[ClientId] = EResourcePhase::PENDING;
	m_aLoadingStartTick[ClientId] = -1;
	ResetSkinReminder(ClientId);
}

void CResourceRoom::ClearAll()
{
	std::memset(m_aPhase, 0, sizeof(m_aPhase));
	std::memset(m_aLoadingStartTick, 0, sizeof(m_aLoadingStartTick));
	std::memset(m_aNextSkinReminderTick, 0, sizeof(m_aNextSkinReminderTick));
	for(int &Tick : m_aLoadingStartTick)
		Tick = -1;
}

} // namespace doudizhu
