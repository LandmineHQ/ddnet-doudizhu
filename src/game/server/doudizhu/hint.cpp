#include "hint.h"

#include <algorithm>

namespace doudizhu {

bool HintSelection(const CCardList &Hand, const CCardList &Play, bool *pSelected, int HandLimit, int *pSelectedCount)
{
	if(pSelected == nullptr || pSelectedCount == nullptr || HandLimit <= 0)
		return false;
	const int Limit = std::min(HandLimit, static_cast<int>(Hand.size()));
	// The caller owns HandLimit entries, so all of them are cleared. A mark left
	// behind beyond the current hand would come back when the next hand is dealt.
	std::fill(pSelected, pSelected + HandLimit, false);
	*pSelectedCount = 0;
	if(Play.empty() || Play.size() > static_cast<size_t>(Limit))
		return false;

	int Count = 0;
	for(const CCard &Card : Play)
	{
		int Match = -1;
		for(int Index = 0; Index < Limit; Index++)
		{
			// An index is only usable once, so a pair of the same rank selects two
			// different cards instead of the same one twice.
			if(!pSelected[Index] && Hand[Index] == Card)
			{
				Match = Index;
				break;
			}
		}
		if(Match < 0)
			return false;
		pSelected[Match] = true;
		Count++;
	}
	*pSelectedCount = Count;
	return true;
}

} // namespace doudizhu
