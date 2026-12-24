// PostgreSQL 18.7 interval fields and the four outputs of interval_out.
#pragma once

#include <cstdint>

namespace qb::pg::test {

struct IntervalText {
    std::int32_t months;
    std::int32_t days;
    std::int64_t micros;
    const char  *postgres;
    const char  *sql_standard;
    const char  *postgres_verbose;
    const char  *iso_8601;
};

inline constexpr IntervalText interval_texts[] = {
    {0, 0, 0LL, "00:00:00", "0", "@ 0", "PT0S"},
    {0, 0, 5000000LL, "00:00:05", "0:00:05", "@ 5 secs", "PT5S"},
    {0, 0, 9000000000LL, "02:30:00", "2:30:00", "@ 2 hours 30 mins", "PT2H30M"},
    {0, 1, 0LL, "1 day", "1 0:00:00", "@ 1 day", "P1D"},
    {0, -1, 0LL, "-1 days", "-1 0:00:00", "@ 1 day ago", "P-1D"},
    {0, 2, 0LL, "2 days", "2 0:00:00", "@ 2 days", "P2D"},
    {1, 0, 0LL, "1 mon", "0-1", "@ 1 mon", "P1M"},
    {14, 0, 0LL, "1 year 2 mons", "1-2", "@ 1 year 2 mons", "P1Y2M"},
    {14, 0, 0LL, "1 year 2 mons", "1-2", "@ 1 year 2 mons", "P1Y2M"},
    {14, 3, 14706000000LL, "1 year 2 mons 3 days 04:05:06", "+1-2 +3 +4:05:06", "@ 1 year 2 mons 3 days 4 hours 5 mins 6 secs",
     "P1Y2M3DT4H5M6S"},
    {-14, 3, -14706000000LL, "-1 years -2 mons +3 days -04:05:06", "-1-2 +3 -4:05:06", "@ 1 year 2 mons -3 days 4 hours 5 mins 6 secs ago",
     "P-1Y-2M3DT-4H-5M-6S"},
    {0, 0, -14706000000LL, "-04:05:06", "-4:05:06", "@ 4 hours 5 mins 6 secs ago", "PT-4H-5M-6S"},
    {0, 0, 500000LL, "00:00:00.5", "0:00:00.5", "@ 0.5 secs", "PT0.5S"},
    {0, 0, 1000001LL, "00:00:01.000001", "0:00:01.000001", "@ 1.000001 secs", "PT1.000001S"},
    {0, 0, -1LL, "-00:00:00.000001", "-0:00:00.000001", "@ 0.000001 secs ago", "PT-0.000001S"},
    {0, 0, 360000000000LL, "100:00:00", "100:00:00", "@ 100 hours", "PT100H"},
    {0, 1, -1000000LL, "1 day -00:00:01", "+0-0 +1 -0:00:01", "@ 1 day -1 sec", "P1DT-1S"},
    {-1, 1, 0LL, "-1 mons +1 day", "-0-1 +1 +0:00:00", "@ 1 mon -1 days ago", "P-1M1D"},
    {0, 3, 14706700000LL, "3 days 04:05:06.7", "3 4:05:06.7", "@ 3 days 4 hours 5 mins 6.7 secs", "P3DT4H5M6.7S"},
    {2136000000, 0, 0LL, "178000000 years", "178000000-0", "@ 178000000 years", "P178000000Y"},
    {-2136000000, 0, 0LL, "-178000000 years", "-178000000-0", "@ 178000000 years ago", "P-178000000Y"},
    {0, 2147483647, 0LL, "2147483647 days", "2147483647 0:00:00", "@ 2147483647 days", "P2147483647D"},
    {0, 0, 93721000000LL, "26:02:01", "26:02:01", "@ 26 hours 2 mins 1 sec", "PT26H2M1S"},
    {12, 0, 0LL, "1 year", "1-0", "@ 1 year", "P1Y"},
    {-12, 0, 0LL, "-1 years", "-1-0", "@ 1 year ago", "P-1Y"},
    {1, 1, 1LL, "1 mon 1 day 00:00:00.000001", "+0-1 +1 +0:00:00.000001", "@ 1 mon 1 day 0.000001 secs", "P1M1DT0.000001S"},
    {0, 0, 86400000000LL, "24:00:00", "24:00:00", "@ 24 hours", "PT24H"},
    {0, 0, 9223372036854775807LL, "2562047788:00:54.775807", "2562047788:00:54.775807", "@ 2562047788 hours 54.775807 secs",
     "PT2562047788H54.775807S"},
};

} // namespace qb::pg::test
