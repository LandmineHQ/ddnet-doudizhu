#include "verification.h"

#include <algorithm>
#include <cstring>

namespace doudizhu
{
namespace
{
// Uniform value below Bound. Rejection instead of a modulo keeps a skewed
// generator from favouring the first cards of the deck.
bool RandomBelow(CPrng &Prng, int Bound, int *pOut)
{
	if(Bound <= 0)
		return false;
	// The limit is 2^32 rounded down to a multiple of Bound, which does not fit a
	// uint32_t when Bound divides 2^32: Bound = 8, 4, 2 or 1 makes the remainder
	// zero and the limit exactly 2^32. Keeping it 64 bit is what makes those
	// bounds work at all; a 32 bit limit wrapped to 0 there and made every draw
	// fail, so no challenge could ever be generated.
	const uint64_t Limit = (uint64_t(1) << 32) - ((uint64_t(1) << 32) % static_cast<uint32_t>(Bound));
	for(int Attempt = 0; Attempt < 1024; Attempt++)
	{
		const uint32_t Value = Prng.RandomBits();
		if(static_cast<uint64_t>(Value) >= Limit)
			continue;
		*pOut = static_cast<int>(Value % static_cast<uint32_t>(Bound));
		return true;
	}
	return false;
}

} // namespace

bool CVerificationRoom::InRange(int ClientId) const
{
	return ClientId >= 0 && ClientId < MAX_CLIENTS;
}

const CVerificationChallenge &CVerificationRoom::EmptyChallenge()
{
	static const CVerificationChallenge s_Empty;
	return s_Empty;
}

bool CVerificationRoom::InRoom(int ClientId) const
{
	return InRange(ClientId) && m_aChallenges[ClientId].m_Active;
}

bool CVerificationRoom::HasChallenge(int ClientId) const
{
	return InRoom(ClientId);
}

const CVerificationChallenge &CVerificationRoom::Challenge(int ClientId) const
{
	if(!InRange(ClientId))
		return EmptyChallenge();
	return m_aChallenges[ClientId];
}

bool CVerificationRoom::Begin(int ClientId, const uint64_t aSeed[2])
{
	if(!InRange(ClientId) || aSeed == nullptr)
		return false;
	// CPrng::Seed takes a mutable pair, because it describes the stream with the
	// seed it was given. Copying the caller's seed keeps Begin() free of a cast.
	uint64_t aMutableSeed[2] = {aSeed[0], aSeed[1]};
	m_aPrng[ClientId].Seed(aMutableSeed);
	return Generate(ClientId);
}

// Builds one whole challenge: eight distinct candidates out of a shuffled deck,
// then four distinct code cards drawn from those eight. The code is ordered, so
// the same four cards in another order is another answer.
bool CVerificationRoom::Generate(int ClientId)
{
	CVerificationChallenge &Challenge = m_aChallenges[ClientId];
	// The round number survives the reset of the value: a refreshed challenge is
	// the next round of the same connection, and the room reads it to tell a
	// failed attempt from the first one.
	const int NextRound = Challenge.m_Round + 1;
	CCardList Deck = StandardDeck();
	CPrng &Prng = m_aPrng[ClientId];
	if(!ShuffleDeck(Deck, [&Prng]() { return Prng.RandomBits(); }))
		return false;

	Challenge = CVerificationChallenge{};
	Challenge.m_Round = NextRound;
	for(int Index = 0; Index < VERIFICATION_CANDIDATE_COUNT; Index++)
		Challenge.m_aCandidates[Index] = Deck[Index];

	// A second pass over a copy of the candidates, so the code can only name a
	// card the viewer can actually click.
	CCard aPool[VERIFICATION_CANDIDATE_COUNT];
	std::memcpy(aPool, Challenge.m_aCandidates, sizeof(aPool));
	for(int Index = 0; Index < VERIFICATION_CODE_LENGTH; Index++)
	{
		const int Remaining = VERIFICATION_CANDIDATE_COUNT - Index;
		int Pick = 0;
		if(!RandomBelow(Prng, Remaining, &Pick))
			return false;
		Challenge.m_aCode[Index] = aPool[Pick];
		for(int Move = Pick; Move + 1 < Remaining; Move++)
			aPool[Move] = aPool[Move + 1];
	}

	Challenge.m_Active = true;
	Challenge.m_SelectionCount = 0;
	return true;
}

bool CVerificationRoom::IsSelected(int ClientId, int CandidateIndex) const
{
	if(!InRoom(ClientId) || CandidateIndex < 0 || CandidateIndex >= VERIFICATION_CANDIDATE_COUNT)
		return false;
	const CVerificationChallenge &Challenge = m_aChallenges[ClientId];
	for(int Index = 0; Index < Challenge.m_SelectionCount; Index++)
	{
		if(Challenge.m_aSelection[Index] == CandidateIndex)
			return true;
	}
	return false;
}

bool CVerificationRoom::Toggle(int ClientId, int CandidateIndex)
{
	if(!InRoom(ClientId))
		return false;
	if(CandidateIndex < 0 || CandidateIndex >= VERIFICATION_CANDIDATE_COUNT)
		return false;
	CVerificationChallenge &Challenge = m_aChallenges[ClientId];
	for(int Index = 0; Index < Challenge.m_SelectionCount; Index++)
	{
		if(Challenge.m_aSelection[Index] != CandidateIndex)
			continue;
		// Deselect: the later entries move up, so the remaining cards keep the
		// order they were clicked in.
		for(int Move = Index; Move + 1 < Challenge.m_SelectionCount; Move++)
			Challenge.m_aSelection[Move] = Challenge.m_aSelection[Move + 1];
		Challenge.m_SelectionCount--;
		Challenge.m_aSelection[Challenge.m_SelectionCount] = 0;
		return true;
	}
	// A full selection is final until the viewer deselects one. Ignoring the
	// click keeps the sequence comparable to the four card code.
	if(Challenge.m_SelectionCount >= VERIFICATION_CODE_LENGTH)
		return false;
	Challenge.m_aSelection[Challenge.m_SelectionCount++] = CandidateIndex;
	return true;
}

void CVerificationRoom::ClearSelection(int ClientId)
{
	if(!InRange(ClientId))
		return;
	CVerificationChallenge &Challenge = m_aChallenges[ClientId];
	Challenge.m_SelectionCount = 0;
	std::memset(Challenge.m_aSelection, 0, sizeof(Challenge.m_aSelection));
}

CVerificationRoom::ESubmitResult CVerificationRoom::Submit(int ClientId)
{
	if(!InRoom(ClientId))
		return ESubmitResult::REJECTED;
	CVerificationChallenge &Challenge = m_aChallenges[ClientId];
	bool Match = Challenge.m_SelectionCount == VERIFICATION_CODE_LENGTH;
	for(int Index = 0; Match && Index < VERIFICATION_CODE_LENGTH; Index++)
	{
		const int Candidate = Challenge.m_aSelection[Index];
		if(Candidate < 0 || Candidate >= VERIFICATION_CANDIDATE_COUNT)
			Match = false;
		else if(!(Challenge.m_aCandidates[Candidate] == Challenge.m_aCode[Index]))
			Match = false;
	}
	if(Match)
	{
		Challenge.m_Failed = false;
		return ESubmitResult::CORRECT;
	}

	// A wrong answer replaces the whole challenge: new candidates, a new code,
	// and an empty selection. Keeping either of the two would let the viewer
	// retry against cards they have already read.
	if(!Generate(ClientId))
	{
		Challenge.m_Active = false;
		Challenge.m_Failed = true;
		return ESubmitResult::REJECTED;
	}
	Challenge.m_Failed = true;
	return ESubmitResult::WRONG;
}

void CVerificationRoom::Clear(int ClientId)
{
	if(!InRange(ClientId))
		return;
	m_aChallenges[ClientId] = CVerificationChallenge{};
}

void CVerificationRoom::ClearAll()
{
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
		m_aChallenges[ClientId] = CVerificationChallenge{};
}

} // namespace doudizhu
