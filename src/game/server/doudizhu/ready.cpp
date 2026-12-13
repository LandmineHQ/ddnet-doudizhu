#include "ready.h"

namespace doudizhu {

namespace {
// Seconds passed since the seat was taken for each reminder. The long wait is
// reported at 30, 20 and 10 seconds remaining, then once per second.
const int s_aElapsed[READY_REMINDER_COUNT] = {0, 10, 20, 25, 26, 27, 28, 29};
} // namespace

int ReadyReminderElapsed(int Index)
{
	if(Index < 0 || Index >= READY_REMINDER_COUNT)
		return -1;
	return s_aElapsed[Index];
}

int ReadyReminderRemaining(int Index)
{
	const int Elapsed = ReadyReminderElapsed(Index);
	if(Elapsed < 0)
		return -1;
	return READY_COUNTDOWN_SECONDS - Elapsed;
}

int ReadyRemindersDue(int Elapsed)
{
	int Due = 0;
	while(Due < READY_REMINDER_COUNT && s_aElapsed[Due] <= Elapsed)
		Due++;
	return Due;
}

} // namespace doudizhu
