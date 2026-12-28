#include <nucleus/fs/dostime.h>
#include <nucleus/time/timer.h>

#define SECONDS_PER_DAY (24 * 60 * 60)

static const u16 days_before_month[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };

#define DAYS_UNTIL_1980 3652
#define LAST_DAY 46750              // 2107-12-31, counted from 1980

// Days since 1980. No year up to 2107 breaks the simple rule, except 2100.
static u32 days_to_year(u32 year) {
    return year * 365 + (year + 3) / 4 - (year > 120);
}

static bool is_leap(u32 year) {
    return !(year % 4) && year != 120;
}

i64 dos_time_to_ns(u16 time, u16 date) {
    u32 year = date >> 9, month = date >> 5 & 15, day = date & 31;

    month = month < 1 ? 1 : month > 12 ? 12 : month;
    day = day ? day : 1;

    u64 days = DAYS_UNTIL_1980 + days_to_year(year) + days_before_month[month - 1] + day - 1;

    days += month > 2 && is_leap(year);

    i64 seconds = days * SECONDS_PER_DAY + (time >> 11) * 3600 + (time >> 5 & 63) * 60 + (time & 31) * 2;

    return seconds * NSEC_PER_SEC;
}

void ns_to_dos_time(i64 ns, u16* time, u16* date, u8* cs) {
    i64 since_1980 = ns - DAYS_UNTIL_1980 * (i64)SECONDS_PER_DAY * NSEC_PER_SEC;
    i64 seconds = since_1980 < 0 ? 0 : since_1980 / NSEC_PER_SEC;
    i64 days = seconds / SECONDS_PER_DAY;
    u32 rest = seconds % SECONDS_PER_DAY;

    if (days > LAST_DAY) {
        days = LAST_DAY;
        rest = SECONDS_PER_DAY - 2;
    }

    u32 year = days / 365;

    while (days_to_year(year) > days)
        year--;

    days -= days_to_year(year);

    u32 month = 12;

    while (days_before_month[month - 1] + (month > 2 && is_leap(year)) > days)
        month--;

    days -= days_before_month[month - 1] + (month > 2 && is_leap(year));

    if (time)
        *time = rest / 3600 << 11 | rest / 60 % 60 << 5 | rest % 60 / 2;

    if (date)
        *date = year << 9 | month << 5 | (days + 1);

    if (cs)
        *cs = since_1980 < 0 ? 0 : seconds % 2 * 100 + since_1980 % NSEC_PER_SEC / 10000000;
}
