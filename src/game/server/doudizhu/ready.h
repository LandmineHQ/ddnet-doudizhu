#ifndef GAME_SERVER_DOUDIZHU_READY_H
#define GAME_SERVER_DOUDIZHU_READY_H

namespace doudizhu {

// Automatic ready countdown of a seated player. A player who takes a seat is
// ready after a fixed delay, so a table never waits for somebody who walked away
// after joining. The countdown is announced with a fixed timetable instead of a
// line every second: the long wait is reported three times, and the last five
// seconds once per second.
//
// The timetable is the single source of truth for both the announcement and the
// tests. It is expressed in whole seconds that have passed since the seat was
// taken, because the server tick rate is not part of the rule.
constexpr int READY_COUNTDOWN_SECONDS = 30;
constexpr int READY_REMINDER_COUNT = 8;

// Seconds that have passed since the seat was taken, for reminder `Index`:
// 0, 10, 20, 25, 26, 27, 28, 29. Those correspond to 30, 20, 10, 5, 4, 3, 2 and
// 1 seconds remaining. Returns -1 for an index outside the timetable.
int ReadyReminderElapsed(int Index);

// Seconds remaining that reminder `Index` announces: 30, 20, 10, 5, 4, 3, 2, 1.
// Returns -1 for an index outside the timetable.
int ReadyReminderRemaining(int Index);

// Number of reminders that are already due after `Elapsed` whole seconds, which
// is also the index of the next reminder to send. A countdown of `Elapsed` at or
// beyond READY_COUNTDOWN_SECONDS has every reminder due.
int ReadyRemindersDue(int Elapsed);

} // namespace doudizhu

#endif // GAME_SERVER_DOUDIZHU_READY_H
