/**
 * @file    nmea_parser.c
 * @brief   L2 中间层：NMEA 解析实现（纯函数）
 *
 * 所有函数都不带状态、不做 IO，可被离线自检直接调用。
 */
#include <string.h>
#include <stdlib.h>
#include "nmea_parser.h"

bool nmea_split(char *line, nmea_sentence_t *out)
{
    if (!line || !out || line[0] != '$') {
        return false;
    }
    memset(out, 0, sizeof(*out));

    /* 截掉校验和，避免它混进最后一个字段 */
    char *star = strchr(line, '*');
    if (star) {
        *star = '\0';
    }

    int   n = 0;
    char *p = line + 1;                 /* 跳过 '$' */
    while (n < NMEA_MAX_FIELDS) {
        char  *comma = strchr(p, ',');
        size_t len   = comma ? (size_t)(comma - p) : strlen(p);
        if (len >= NMEA_MAX_FIELD) {
            len = NMEA_MAX_FIELD - 1;   /* 超长字段截断，保证不越界 */
        }
        memcpy(out->field[n], p, len);
        out->field[n][len] = '\0';
        n++;
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    out->count = n;

    const char *id = out->field[0];
    size_t      idlen = strlen(id);
    if (idlen < 3) {
        return false;
    }
    if (idlen >= 5) {
        memcpy(out->talker, id, 2);
        out->talker[2] = '\0';
        memcpy(out->type, id + 2, 3);
        out->type[3] = '\0';
    } else {
        out->talker[0] = '\0';
        memcpy(out->type, id, 3);
        out->type[3] = '\0';
    }
    return true;
}

bool nmea_checksum_ok(const char *line)
{
    if (!line || line[0] != '$') {
        return false;
    }
    const char *star = strchr(line, '*');
    if (!star || star[1] == '\0' || star[2] == '\0') {
        return false;
    }

    uint8_t sum = 0;
    for (const char *p = line + 1; p < star; p++) {
        sum ^= (uint8_t)(*p);
    }

    /* 两个十六进制字符，不依赖 sscanf */
    unsigned v = 0;
    for (int i = 1; i <= 2; i++) {
        char c = star[i];
        unsigned d;
        if (c >= '0' && c <= '9')      { d = (unsigned)(c - '0'); }
        else if (c >= 'A' && c <= 'F') { d = (unsigned)(c - 'A' + 10); }
        else if (c >= 'a' && c <= 'f') { d = (unsigned)(c - 'a' + 10); }
        else                           { return false; }
        v = (v << 4) | d;
    }
    return (uint8_t)v == sum;
}

bool nmea_to_deg(const char *val, const char *hemi, double *deg)
{
    if (!val || !*val || !deg) {
        return false;
    }
    double v   = atof(val);
    int    d   = (int)(v / 100.0);
    double min = v - (double)d * 100.0;
    double out = (double)d + min / 60.0;
    if (hemi && (*hemi == 'S' || *hemi == 'W')) {
        out = -out;
    }
    *deg = out;
    return true;
}

static bool is_digits(const char *s, int n)
{
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}

bool nmea_parse_utc(const char *s, int *h, int *m, int *sec)
{
    if (!s || strlen(s) < 6 || !is_digits(s, 6)) {
        return false;
    }
    int hh = (s[0] - '0') * 10 + (s[1] - '0');
    int mm = (s[2] - '0') * 10 + (s[3] - '0');
    int ss = (s[4] - '0') * 10 + (s[5] - '0');
    if (hh > 23 || mm > 59 || ss > 60) {     /* 60 = 闰秒 */
        return false;
    }
    if (h)   { *h = hh; }
    if (m)   { *m = mm; }
    if (sec) { *sec = ss; }
    return true;
}

bool nmea_date_valid(int y, int mo, int d)
{
    return (y >= 2020 && y <= 2099 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31);
}

bool nmea_parse_date_ddmmyy(const char *s, int *y, int *mo, int *d)
{
    if (!s || strlen(s) < 6 || !is_digits(s, 6)) {
        return false;
    }
    int dd = (s[0] - '0') * 10 + (s[1] - '0');
    int mm = (s[2] - '0') * 10 + (s[3] - '0');
    int yy = (s[4] - '0') * 10 + (s[5] - '0');
    yy += (yy < 80) ? 2000 : 1900;
    if (!nmea_date_valid(yy, mm, dd)) {
        return false;
    }
    if (y)  { *y = yy; }
    if (mo) { *mo = mm; }
    if (d)  { *d = dd; }
    return true;
}

int64_t nmea_days_from_civil(int y, int m, int d)
{
    y -= (m <= 2);
    int      era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)(d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}
