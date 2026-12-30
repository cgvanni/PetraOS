/* ucrt_time.c -- UCRT time & locale functions for PetraOS ucrtbase.dll. */
#include "ucrt_int.h"

long g_ucrt_timezone = 0;
int g_ucrt_daylight = 0;
static char g_tz_std[16] = "UTC";
static char g_tz_dst[16] = "";
char *g_ucrt_tzname[2] = {g_tz_std, g_tz_dst};

static ULONGLONG g_clock_start_ms = 0;
static CRITICAL_SECTION g_loc_cs;
static volatile LONG g_loc_cs_state = 0;

static void ucrt_ensure_loc_cs(void)
{
    if (InterlockedCompareExchange(&g_loc_cs_state, 1, 0) == 0) {
        InitializeCriticalSection(&g_loc_cs);
        InterlockedExchange(&g_loc_cs_state, 2);
    } else {
        while (InterlockedCompareExchange(&g_loc_cs_state, 2, 2) != 2) {
            Sleep(0);
        }
    }
}

void ucrt_time_init(void)
{
    g_clock_start_ms = GetTickCount64();
    ucrt_ensure_loc_cs();
}

/* --------------------------------------------------- Calendar math (Howard Hinnant civil
 * algorithm) */

static int is_leap(int y) { return (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)); }

static const int g_mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097LL + (int64_t)doe - 719468LL;
}

static void civil_from_days(int64_t z, int *out_y, int *out_m, int *out_d)
{
    z += 719468LL;
    int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    unsigned doe = (unsigned)(z - era * 146097LL);
    unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = (int64_t)yoe + era * 400LL;
    unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    unsigned mp = (5u * doy + 2u) / 153u;
    unsigned d = doy - (153u * mp + 2u) / 5u + 1u;
    unsigned m = mp + (mp < 10u ? 3u : -9u);
    y += (m <= 2u);
    *out_y = (int)y;
    *out_m = (int)m;
    *out_d = (int)d;
}

ucrt_time64_t __cdecl ucrt_time64(ucrt_time64_t *t)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ucrt_time64_t sec = ucrt_filetime_to_time64(&ft);

    if (t) {
        *t = sec;
    }

    return sec;
}

ucrt_time32_t __cdecl ucrt_time32(ucrt_time32_t *t)
{
    ucrt_time32_t sec = (ucrt_time32_t)ucrt_time64(NULL);

    if (t) {
        *t = sec;
    }

    return sec;
}

static void tm_set_invalid(UCRT_TM *out)
{
    if (out) {
        out->tm_sec = out->tm_min = out->tm_hour = -1;
        out->tm_mday = out->tm_mon = out->tm_year = -1;
        out->tm_wday = out->tm_yday = out->tm_isdst = -1;
    }
}

static void decompose_time64(UCRT_TM *out, int64_t sec)
{
    int64_t days = sec / 86400LL;

    int64_t rem = sec % 86400LL;
    if (rem < 0) {
        rem += 86400LL;
        days--;
    }

    int y, m, d;
    civil_from_days(days, &y, &m, &d);
    int yday = d - 1;
    for (int i = 0; i < m - 1; i++) {
        yday += g_mdays[i];
    }

    if (m > 2 && is_leap(y)) {
        yday++;
    }

    int wday = (int)((days + 4) % 7);
    if (wday < 0) {
        wday += 7;
    }

    out->tm_sec = (int)(rem % 60);
    out->tm_min = (int)((rem / 60) % 60);
    out->tm_hour = (int)(rem / 3600);
    out->tm_mday = d;
    out->tm_mon = m - 1;
    out->tm_year = y - 1900;
    out->tm_wday = wday;
    out->tm_yday = yday;
    out->tm_isdst = 0;
}

errno_t __cdecl ucrt_gmtime64_s(UCRT_TM *out, const ucrt_time64_t *t)
{
    if (!out || !t || *t < 0 || *t > 32535215999LL) {
        tm_set_invalid(out);
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    decompose_time64(out, *t);
    return 0;
}

UCRT_TM *__cdecl ucrt_gmtime64(const ucrt_time64_t *t)
{
    UCRT_PTD *ptd = ucrt_get_ptd();
    if (ucrt_gmtime64_s(&ptd->gmtime_buf, t) != 0) {
        return NULL;
    }

    return &ptd->gmtime_buf;
}

errno_t __cdecl ucrt_localtime64_s(UCRT_TM *out, const ucrt_time64_t *t)
{
    if (!out || !t || *t < 0 || *t > 32535215999LL) {
        tm_set_invalid(out);
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    int64_t local = *t - (int64_t)g_ucrt_timezone;
    decompose_time64(out, local);
    return 0;
}

UCRT_TM *__cdecl ucrt_localtime64(const ucrt_time64_t *t)
{
    UCRT_PTD *ptd = ucrt_get_ptd();
    if (ucrt_localtime64_s(&ptd->localtime_buf, t) != 0) {
        return NULL;
    }

    return &ptd->localtime_buf;
}

ucrt_time64_t __cdecl ucrt_mkgmtime64(UCRT_TM *tm)
{
    if (!tm) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    int64_t y = (int64_t)tm->tm_year + 1900;

    int64_t m = tm->tm_mon;
    if (m < 0 || m >= 12) {
        y += m / 12;
        m %= 12;

        if (m < 0) {
            m += 12;
            y--;
        }
    }

    int64_t days = days_from_civil(y, (unsigned)(m + 1), 1) + ((int64_t)tm->tm_mday - 1);

    int64_t sec = days * 86400LL + (int64_t)tm->tm_hour * 3600LL + (int64_t)tm->tm_min * 60LL +
                  (int64_t)tm->tm_sec;
    if (sec < 0 || ucrt_gmtime64_s(tm, &sec) != 0) {
        *ucrt_errno_ptr() = U_EINVAL;
        return -1;
    }

    return sec;
}

ucrt_time64_t __cdecl ucrt_mktime64(UCRT_TM *tm)
{
    ucrt_time64_t s = ucrt_mkgmtime64(tm);
    if (s < 0) {
        return -1;
    }

    s += (ucrt_time64_t)g_ucrt_timezone;
    return s;
}

double __cdecl ucrt_difftime64(ucrt_time64_t t1, ucrt_time64_t t0) { return (double)(t1 - t0); }

int __cdecl ucrt_timespec64_get(UCRT_TIMESPEC64 *ts, int base)
{
    if (!ts || base != U_TIME_UTC) {
        return 0;
    }

    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;

    const uint64_t EPOCH_DIFF = UCRT_EPOCH_DIFF_100NS;
    if (ticks < EPOCH_DIFF) {
        ts->tv_sec = 0;
        ts->tv_nsec = 0;
        return base;
    }

    uint64_t rel = ticks - EPOCH_DIFF;
    ts->tv_sec = (ucrt_time64_t)(rel / 10000000ULL);
    ts->tv_nsec = (long)((rel % 10000000ULL) * 100ULL);
    return base;
}

int __cdecl ucrt_timespec32_get(UCRT_TIMESPEC32 *ts, int base)
{
    if (!ts || base != 1) {
        return 0;
    }

    UCRT_TIMESPEC64 ts64;

    int r = ucrt_timespec64_get(&ts64, base);
    if (r) {
        ts->tv_sec = (ucrt_time32_t)ts64.tv_sec;
        ts->tv_nsec = ts64.tv_nsec;
    }

    return r;
}

errno_t __cdecl ucrt_ftime64_s(UCRT_TIMEB64 *tb)
{
    if (!tb) {
        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    UCRT_TIMESPEC64 ts;
    ucrt_timespec64_get(&ts, 1);
    tb->time = ts.tv_sec;
    tb->millitm = (uint16_t)(ts.tv_nsec / 1000000L);
    tb->timezone = (int16_t)(g_ucrt_timezone / 60);
    tb->dstflag = (int16_t)g_ucrt_daylight;
    return 0;
}

void __cdecl ucrt_ftime64(UCRT_TIMEB64 *tb) { ucrt_ftime64_s(tb); }

ucrt_clock_t __cdecl ucrt_clock(void)
{
    return (ucrt_clock_t)(GetTickCount64() - g_clock_start_ms);
}

errno_t __cdecl ucrt_get_daylight(int *p)
{
    if (!p) {
        return U_EINVAL;
    }

    *p = g_ucrt_daylight;
    return 0;
}
errno_t __cdecl ucrt_get_timezone(long *p)
{
    if (!p) {
        return U_EINVAL;
    }

    *p = g_ucrt_timezone;
    return 0;
}
int *__cdecl ucrt_p_daylight(void) { return &g_ucrt_daylight; }
long *__cdecl ucrt_p_timezone(void) { return &g_ucrt_timezone; }
char **__cdecl ucrt_p_tzname(void) { return g_ucrt_tzname; }
void __cdecl ucrt_tzset(void) {}

errno_t __cdecl ucrt_get_tzname(size_t *ret, char *buf, size_t bufsz, int idx)
{
    if (!ret || idx < 0 || idx > 1 || (bufsz > 0 && !buf)) {
        return U_EINVAL;
    }

    const char *s = g_ucrt_tzname[idx];
    size_t n = ucrt_strlen(s) + 1;
    *ret = n;

    if (bufsz == 0) {
        return 0;
    }

    if (bufsz < n) {
        return U_ERANGE;
    }

    ucrt_mcopy(buf, s, n);
    return 0;
}

/* --------------------------------------------------- strftime / ctime / Getdays / Getmonths */

static const char *const g_wday_abbr[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *const g_wday_full[7] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                           "Thursday", "Friday", "Saturday"};
static const char *const g_mon_abbr[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                           "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
static const char *const g_mon_full[12] = {"January",   "February", "March",    "April",
                                           "May",       "June",     "July",     "August",
                                           "September", "October",  "November", "December"};

static void sf_put_ch(char *buf, size_t maxsz, size_t *pos, char c)
{
    if (*pos + 1 < maxsz) {
        buf[*pos] = c;
    }

    (*pos)++;
}

static void sf_put_str(char *buf, size_t maxsz, size_t *pos, const char *s)
{
    while (*s) {
        sf_put_ch(buf, maxsz, pos, *s++);
    }
}

static void sf_put_int(char *buf, size_t maxsz, size_t *pos, int val, int width, char pad)
{
    char tmp[16];
    int neg = 0;
    unsigned int u;

    if (val < 0) {
        neg = 1;
        u = (unsigned int)(-(int64_t)val);
    } else {
        u = (unsigned int)val;
    }

    int len = 0;
    do {
        tmp[len++] = (char)('0' + (u % 10));
        u /= 10;
    } while (u);

    if (neg) {
        sf_put_ch(buf, maxsz, pos, '-');
    }

    for (int i = len; i < width; i++) {
        sf_put_ch(buf, maxsz, pos, pad);
    }
    for (int i = len - 1; i >= 0; i--) {
        sf_put_ch(buf, maxsz, pos, tmp[i]);
    }
}

static int iso_weeks_in_year(int y)
{
    int jan1_wday = (int)((days_from_civil((int64_t)y, 1, 1) + 4) % 7);
    if (jan1_wday < 0) {
        jan1_wday += 7;
    }

    return (jan1_wday == 4 || (is_leap(y) && jan1_wday == 3)) ? 53 : 52;
}

static void iso_week_from_tm(const UCRT_TM *tm, int *out_year, int *out_week)
{
    int y = tm->tm_year + 1900;
    int iso_wday = (tm->tm_wday == 0) ? 7 : tm->tm_wday;

    int w = (tm->tm_yday + 11 - iso_wday) / 7;
    if (w < 1) {
        y--;
        w = iso_weeks_in_year(y);
    } else if (w > iso_weeks_in_year(y)) {
        y++;
        w = 1;
    }

    *out_year = y;
    *out_week = w;
}

size_t __cdecl ucrt_strftime(char *buf, size_t maxsz, const char *fmt, const UCRT_TM *tm)
{
    if (!buf || !fmt || !tm || maxsz == 0) {
        return 0;
    }

    size_t pos = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            sf_put_ch(buf, maxsz, &pos, *p);
            continue;
        }

        p++;

        if (*p == '#' || *p == 'E' || *p == 'O') {
            p++;
        }

        if (!*p) {
            buf[0] = '\0';
            *ucrt_errno_ptr() = U_EINVAL;
            return 0;
        }

        switch (*p) {
        case '%': sf_put_ch(buf, maxsz, &pos, '%'); break;
        case 'a':
            sf_put_str(buf, maxsz, &pos,
                       (tm->tm_wday >= 0 && tm->tm_wday < 7) ? g_wday_abbr[tm->tm_wday] : "?");
            break;
        case 'A':
            sf_put_str(buf, maxsz, &pos,
                       (tm->tm_wday >= 0 && tm->tm_wday < 7) ? g_wday_full[tm->tm_wday] : "?");
            break;
        case 'b':
        case 'h':
            sf_put_str(buf, maxsz, &pos,
                       (tm->tm_mon >= 0 && tm->tm_mon < 12) ? g_mon_abbr[tm->tm_mon] : "?");
            break;
        case 'B':
            sf_put_str(buf, maxsz, &pos,
                       (tm->tm_mon >= 0 && tm->tm_mon < 12) ? g_mon_full[tm->tm_mon] : "?");
            break;
        case 'c': {
            char sub[64];
            ucrt_strftime(sub, sizeof(sub), "%a %b %e %H:%M:%S %Y", tm);
            sf_put_str(buf, maxsz, &pos, sub);
            break;
        }
        case 'C': sf_put_int(buf, maxsz, &pos, (tm->tm_year + 1900) / 100, 2, '0'); break;
        case 'd': sf_put_int(buf, maxsz, &pos, tm->tm_mday, 2, '0'); break;
        case 'D':
        case 'x':
            sf_put_int(buf, maxsz, &pos, tm->tm_mon + 1, 2, '0');
            sf_put_ch(buf, maxsz, &pos, '/');
            sf_put_int(buf, maxsz, &pos, tm->tm_mday, 2, '0');
            sf_put_ch(buf, maxsz, &pos, '/');
            sf_put_int(buf, maxsz, &pos, (tm->tm_year + 1900) % 100, 2, '0');
            break;
        case 'e': sf_put_int(buf, maxsz, &pos, tm->tm_mday, 2, ' '); break;
        case 'F':
            sf_put_int(buf, maxsz, &pos, tm->tm_year + 1900, 4, '0');
            sf_put_ch(buf, maxsz, &pos, '-');
            sf_put_int(buf, maxsz, &pos, tm->tm_mon + 1, 2, '0');
            sf_put_ch(buf, maxsz, &pos, '-');
            sf_put_int(buf, maxsz, &pos, tm->tm_mday, 2, '0');
            break;
        case 'g': {
            int iy, iw;
            iso_week_from_tm(tm, &iy, &iw);
            sf_put_int(buf, maxsz, &pos, ((iy % 100) + 100) % 100, 2, '0');
            break;
        }
        case 'G': {
            int iy, iw;
            iso_week_from_tm(tm, &iy, &iw);
            sf_put_int(buf, maxsz, &pos, iy, 4, '0');
            break;
        }
        case 'H': sf_put_int(buf, maxsz, &pos, tm->tm_hour, 2, '0'); break;
        case 'I': {
            int h = tm->tm_hour % 12;
            if (h == 0) {
                h = 12;
            }

            sf_put_int(buf, maxsz, &pos, h, 2, '0');
            break;
        }
        case 'j': sf_put_int(buf, maxsz, &pos, tm->tm_yday + 1, 3, '0'); break;
        case 'm': sf_put_int(buf, maxsz, &pos, tm->tm_mon + 1, 2, '0'); break;
        case 'M': sf_put_int(buf, maxsz, &pos, tm->tm_min, 2, '0'); break;
        case 'n': sf_put_ch(buf, maxsz, &pos, '\n'); break;
        case 'p': sf_put_str(buf, maxsz, &pos, tm->tm_hour < 12 ? "AM" : "PM"); break;
        case 'r': {
            int h = tm->tm_hour % 12;
            if (h == 0) {
                h = 12;
            }

            sf_put_int(buf, maxsz, &pos, h, 2, '0');
            sf_put_ch(buf, maxsz, &pos, ':');
            sf_put_int(buf, maxsz, &pos, tm->tm_min, 2, '0');
            sf_put_ch(buf, maxsz, &pos, ':');
            sf_put_int(buf, maxsz, &pos, tm->tm_sec, 2, '0');
            sf_put_ch(buf, maxsz, &pos, ' ');
            sf_put_str(buf, maxsz, &pos, tm->tm_hour < 12 ? "AM" : "PM");
            break;
        }
        case 'R':
            sf_put_int(buf, maxsz, &pos, tm->tm_hour, 2, '0');
            sf_put_ch(buf, maxsz, &pos, ':');
            sf_put_int(buf, maxsz, &pos, tm->tm_min, 2, '0');
            break;
        case 'S': sf_put_int(buf, maxsz, &pos, tm->tm_sec, 2, '0'); break;
        case 't': sf_put_ch(buf, maxsz, &pos, '\t'); break;
        case 'T':
        case 'X':
            sf_put_int(buf, maxsz, &pos, tm->tm_hour, 2, '0');
            sf_put_ch(buf, maxsz, &pos, ':');
            sf_put_int(buf, maxsz, &pos, tm->tm_min, 2, '0');
            sf_put_ch(buf, maxsz, &pos, ':');
            sf_put_int(buf, maxsz, &pos, tm->tm_sec, 2, '0');
            break;
        case 'u': sf_put_int(buf, maxsz, &pos, tm->tm_wday == 0 ? 7 : tm->tm_wday, 1, '0'); break;
        case 'U': sf_put_int(buf, maxsz, &pos, (tm->tm_yday + 7 - tm->tm_wday) / 7, 2, '0'); break;
        case 'V': {
            int iy, iw;
            iso_week_from_tm(tm, &iy, &iw);
            sf_put_int(buf, maxsz, &pos, iw, 2, '0');
            break;
        }
        case 'w': sf_put_int(buf, maxsz, &pos, tm->tm_wday, 1, '0'); break;
        case 'W':
            sf_put_int(buf, maxsz, &pos,
                       (tm->tm_yday + 7 - (tm->tm_wday ? tm->tm_wday - 1 : 6)) / 7, 2, '0');
            break;
        case 'y': sf_put_int(buf, maxsz, &pos, (tm->tm_year + 1900) % 100, 2, '0'); break;
        case 'Y': sf_put_int(buf, maxsz, &pos, tm->tm_year + 1900, 4, '0'); break;
        case 'z': sf_put_str(buf, maxsz, &pos, "+0000"); break;
        case 'Z': sf_put_str(buf, maxsz, &pos, g_tz_std); break;
        default:
            buf[0] = '\0';
            *ucrt_errno_ptr() = U_EINVAL;
            return 0;
        }
    }

    if (pos >= maxsz) {
        buf[0] = '\0';
        return 0;
    }

    buf[pos] = '\0';
    return pos;
}

size_t __cdecl ucrt_wcsftime(wchar_t *buf, size_t maxsz, const wchar_t *fmt, const UCRT_TM *tm)
{
    if (!buf || !fmt || !tm || maxsz == 0) {
        return 0;
    }

    char *afmt = ucrt_w2a_alloc(fmt);

    char *abuf = (char *)ucrt_malloc(maxsz * 2 + 16);
    if (!afmt || !abuf) {
        if (afmt) {
            ucrt_free(afmt);
        }

        if (abuf) {
            ucrt_free(abuf);
        }

        return 0;
    }

    size_t n = ucrt_strftime(abuf, maxsz * 2 + 16, afmt, tm);
    size_t wn = 0;

    if (n > 0) {
        wn = ucrt_mbstowcs(buf, abuf, maxsz);
        if (wn >= maxsz) {
            buf[0] = 0;
            wn = 0;
        }
    } else {
        buf[0] = 0;
    }

    ucrt_free(afmt);
    ucrt_free(abuf);
    return wn;
}

size_t __cdecl ucrt_Strftime(char *buf, size_t maxsz, const char *fmt, const UCRT_TM *tm,
                             void *lc_time)
{
    (void)lc_time;
    return ucrt_strftime(buf, maxsz, fmt, tm);
}

size_t __cdecl ucrt_Wcsftime(wchar_t *buf, size_t maxsz, const wchar_t *fmt, const UCRT_TM *tm,
                             void *lc_time)
{
    (void)lc_time;
    return ucrt_wcsftime(buf, maxsz, fmt, tm);
}

errno_t __cdecl ucrt_ctime64_s(char *buf, size_t sz, const ucrt_time64_t *t)
{
    if (!buf || sz < 26 || !t) {
        if (buf && sz > 0) {
            buf[0] = '\0';
        }

        *ucrt_errno_ptr() = U_EINVAL;
        return U_EINVAL;
    }

    UCRT_TM tm;

    if (ucrt_localtime64_s(&tm, t) != 0) {
        return U_EINVAL;
    }

    ucrt_strftime(buf, sz, "%a %b %e %H:%M:%S %Y\n", &tm);
    return 0;
}

char *__cdecl ucrt_ctime64(const ucrt_time64_t *t)
{
    UCRT_PTD *ptd = ucrt_get_ptd();
    if (ucrt_ctime64_s(ptd->ctime_buf, sizeof(ptd->ctime_buf), t) != 0) {
        return NULL;
    }

    return ptd->ctime_buf;
}

wchar_t *__cdecl ucrt_wctime64(const ucrt_time64_t *t)
{
    UCRT_PTD *ptd = ucrt_get_ptd();

    char *s = ucrt_ctime64(t);
    if (!s) {
        return NULL;
    }

    for (int i = 0; i < 31 && s[i]; i++) {
        ptd->wctime_buf[i] = (wchar_t)(unsigned char)s[i];
        ptd->wctime_buf[i + 1] = 0;
    }
    return ptd->wctime_buf;
}

char *__cdecl ucrt_Getdays(void)
{
    return ucrt_strdup(
        ":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday");
}
char *__cdecl ucrt_Getmonths(void)
{
    return ucrt_strdup(":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:"
                       "Aug:August:Sep:September:Oct:October:Nov:November:Dec:December");
}
void *__cdecl ucrt_Gettnames(void) { return ucrt_calloc(1, 64); }
wchar_t *__cdecl ucrt_W_Getdays(void)
{
    return ucrt_wcsdup(
        L":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday");
}
wchar_t *__cdecl ucrt_W_Getmonths(void)
{
    return ucrt_wcsdup(L":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:"
                       L"Aug:August:Sep:September:Oct:October:Nov:November:Dec:December");
}
void *__cdecl ucrt_W_Gettnames(void) { return ucrt_calloc(1, 64); }

/* --------------------------------------------------- Locale ("C" locale) */

static char g_c_dot[] = ".";
static char g_c_empty[] = "";
static wchar_t g_w_dot[] = L".";
static wchar_t g_w_empty[] = L"";

static UCRT_LCONV g_c_lconv = {g_c_dot,   g_c_empty, g_c_empty, g_c_empty, g_c_empty, g_c_empty,
                               g_c_empty, g_c_empty, g_c_empty, g_c_empty, CHAR_MAX,  CHAR_MAX,
                               CHAR_MAX,  CHAR_MAX,  CHAR_MAX,  CHAR_MAX,  CHAR_MAX,  CHAR_MAX,
                               g_w_dot,   g_w_empty, g_w_empty, g_w_empty, g_w_empty, g_w_empty,
                               g_w_empty, g_w_empty};

static char g_loc_name_a[] = "C";
static wchar_t g_loc_name_w[] = L"C";
static wchar_t *g_loc_names[6] = {NULL, NULL, NULL, NULL, NULL, NULL};

int __cdecl ucrt_configthreadlocale(int type)
{
    UCRT_PTD *ptd = ucrt_get_ptd();
    int prev = ptd->per_thread_locale ? _ENABLE_PER_THREAD_LOCALE : _DISABLE_PER_THREAD_LOCALE;

    if (type == _ENABLE_PER_THREAD_LOCALE) {
        ptd->per_thread_locale = 1;
    } else if (type == _DISABLE_PER_THREAD_LOCALE) {
        ptd->per_thread_locale = 0;
    }

    return prev;
}

char *__cdecl ucrt_setlocale(int category, const char *locale)
{
    (void)category;

    if (!locale || locale[0] == '\0' || ucrt_strcmp(locale, "C") == 0 ||
        ucrt_strcmp(locale, "POSIX") == 0 || ucrt_stricmp(locale, "en_US.UTF-8") == 0 ||
        ucrt_stricmp(locale, "en-US") == 0 || ucrt_stricmp(locale, ".UTF8") == 0 ||
        ucrt_stricmp(locale, ".UTF-8") == 0) {
        return g_loc_name_a;
    }

    return g_loc_name_a;
}

wchar_t *__cdecl ucrt_wsetlocale(int category, const wchar_t *locale)
{
    (void)category;
    (void)locale;
    return g_loc_name_w;
}

UCRT_LCONV *__cdecl ucrt_localeconv(void) { return &g_c_lconv; }

static UCRT_LOCALE_T g_c_locale_obj = {NULL, NULL};

UCRT_LOCALE_T *__cdecl ucrt_create_locale(int category, const char *locale)
{
    (void)category;
    (void)locale;
    UCRT_LOCALE_T *loc = (UCRT_LOCALE_T *)ucrt_calloc(1, sizeof(UCRT_LOCALE_T));
    return loc ? loc : &g_c_locale_obj;
}

void __cdecl ucrt_free_locale(UCRT_LOCALE_T *loc)
{
    if (loc && loc != &g_c_locale_obj) {
        ucrt_free(loc);
    }
}

void __cdecl ucrt_lock_locales(void)
{
    ucrt_ensure_loc_cs();
    EnterCriticalSection(&g_loc_cs);
}

void __cdecl ucrt_unlock_locales(void)
{
    if (InterlockedCompareExchange(&g_loc_cs_state, 2, 2) == 2) {
        LeaveCriticalSection(&g_loc_cs);
    }
}

unsigned int __cdecl ucrt_lc_codepage_func(void) { return 0; }
unsigned int __cdecl ucrt_lc_collate_cp_func(void) { return 0; }
wchar_t **__cdecl ucrt_lc_locale_name_func(void) { return g_loc_names; }
int __cdecl ucrt_mb_cur_max_func(void) { return g_ucrt_mb_cur_max; }
