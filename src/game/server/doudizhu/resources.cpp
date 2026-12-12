#include "resources.h"

#include <base/str.h>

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
// list is the room flow: LOAD fills the wall, JOIN takes a seat, SPECTATE
// watches, LEAVE returns to the lobby.
const char *const s_apButtonLabels[] = {
	"ready", "bid1", "bid2", "bid3", "nobid", "rob", "norob", "show", "noshow",
	"double", "play", "pass", "ai", "human", "skins", "join", "exit",
	"load", "spectate", "leave"};
static_assert(std::size(s_apButtonLabels) == RESOURCE_LABELLED_BUTTONS, "one label per labelled button");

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
		str_copy(m_aNames[Next++], "ddz1_button", MAX_SKIN_LENGTH);
		for(const char *pLabel : s_apButtonLabels)
		{
			str_format(m_aNames[Next++], MAX_SKIN_LENGTH, "ddz1_button_%s", pLabel);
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
	const int LabelIndex = Index - RESOURCE_FIRST_LABELLED_BUTTON;
	if(LabelIndex < 0 || LabelIndex >= RESOURCE_LABELLED_BUTTONS)
		return "";
	return s_apButtonLabels[LabelIndex];
}

bool CResourceRoom::InRoom(int ClientId) const
{
	if(!InRange(ClientId))
		return false;
	return m_aPhase[ClientId] != EResourcePhase::READY;
}

bool CResourceRoom::IsReady(int ClientId) const
{
	if(!InRange(ClientId))
		return false;
	return m_aPhase[ClientId] == EResourcePhase::READY;
}

EResourcePhase CResourceRoom::Phase(int ClientId) const
{
	if(!InRange(ClientId))
		return EResourcePhase::READY;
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
	if(SettledCount(ClientId, Tick) < RESOURCE_SKIN_COUNT)
		return false;
	m_aPhase[ClientId] = EResourcePhase::READY;
	return true;
}

bool CResourceRoom::ForceReady(int ClientId)
{
	if(!InRange(ClientId))
		return false;
	const bool Changed = m_aPhase[ClientId] != EResourcePhase::READY;
	m_aPhase[ClientId] = EResourcePhase::READY;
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
	if(Phase == EResourcePhase::READY)
		return RESOURCE_SKIN_COUNT;
	const int Elapsed = std::max(0, Tick - m_aLoadingStartTick[ClientId]);
	// Entry 0 appears with the press, entry 1 one step later.
	const int Revealed = Elapsed / RESOURCE_REVEAL_STEP_TICKS + 1;
	return std::min(RESOURCE_SKIN_COUNT, Revealed);
}

int CResourceRoom::SettledCount(int ClientId, int Tick) const
{
	if(!InRange(ClientId))
		return 0;
	const EResourcePhase Phase = m_aPhase[ClientId];
	if(Phase == EResourcePhase::PENDING)
		return 0;
	if(Phase == EResourcePhase::READY)
		return RESOURCE_SKIN_COUNT;
	const int Elapsed = std::max(0, Tick - m_aLoadingStartTick[ClientId]);
	// An entry settles once it has been visible for a full flight.
	const int Settled = (Elapsed - RESOURCE_ENTRY_FLIGHT_TICKS) / RESOURCE_REVEAL_STEP_TICKS + 1;
	return std::clamp(Settled, 0, VisibleCount(ClientId, Tick));
}

int CResourceRoom::LoadingStartTick(int ClientId) const
{
	if(!InRange(ClientId))
		return -1;
	return m_aLoadingStartTick[ClientId];
}

void CResourceRoom::Clear(int ClientId)
{
	if(!InRange(ClientId))
		return;
	m_aPhase[ClientId] = EResourcePhase::PENDING;
	m_aLoadingStartTick[ClientId] = -1;
}

void CResourceRoom::ClearAll()
{
	std::memset(m_aPhase, 0, sizeof(m_aPhase));
	std::memset(m_aLoadingStartTick, 0, sizeof(m_aLoadingStartTick));
	for(int &Tick : m_aLoadingStartTick)
		Tick = -1;
}

} // namespace doudizhu
