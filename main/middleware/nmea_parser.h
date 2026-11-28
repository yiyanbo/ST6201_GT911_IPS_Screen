/**
 * @file    nmea_parser.h
 * @brief   L2 中间层：NMEA 0183 语句解析（纯函数，无 IO、无副作用）
 *
 * 抽出来的原因：
 *   解析逻辑原来和 UART 任务、printf、settimeofday 缠在一起，既不能单测，
 *   也没法离线验证日期换算这类易错点。现在这里是纯函数：
 *   输入一行字符串，输出结构体，不读串口、不打日志、不动系统时钟。
 *
 * 调用方（gnss_atgm336h.c）负责收字节、拼行、发布快照与校准时钟。
 */
#ifndef NMEA_PARSER_H
#define NMEA_PARSER_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NMEA_MAX_FIELDS   24
#define NMEA_MAX_FIELD    16

/** 一条已切分的语句 */
typedef struct {
    char talker[3];                        /* "GP" "BD" "GN" "" */
    char type[4];                          /* "GGA" "RMC" "GSA" "GSV" "ZDA" */
    int  count;                            /* 字段数（含语句标识本身） */
    char field[NMEA_MAX_FIELDS][NMEA_MAX_FIELD];
} nmea_sentence_t;

/**
 * @brief 切分一行 NMEA 语句
 *
 * 要求 line 以 '$' 开头；函数会就地截断（把 '*' 之后清掉，逗号替换为 '\0'），
 * 因此调用方传入可写缓冲区。字段超长自动截断，不会越界。
 *
 * @return true = 结构有效（至少有一个字段且语句标识长度 >= 3）
 */
bool nmea_split(char *line, nmea_sentence_t *out);

/** @brief 校验 '*' 后的异或校验和；无校验和字段时返回 false */
bool nmea_checksum_ok(const char *line);

/** @brief ddmm.mmmm / dddmm.mmmm 转十进制度，hemi 为 'S'/'W' 时取负 */
bool nmea_to_deg(const char *val, const char *hemi, double *deg);

/** @brief "hhmmss(.sss)" → 时分秒；60 秒（闰秒）视为合法 */
bool nmea_parse_utc(const char *s, int *h, int *m, int *sec);

/** @brief RMC 的 "ddmmyy" → 年月日（两位年份：<80 视为 20xx） */
bool nmea_parse_date_ddmmyy(const char *s, int *y, int *mo, int *d);

/** @brief 日期合法性（年份限定 2020~2099，日只做粗检） */
bool nmea_date_valid(int y, int mo, int d);

/** @brief 公历 → 1970-01-01 起的秒数（Howard Hinnant 算法，不依赖时区） */
int64_t nmea_days_from_civil(int y, int m, int d);

#ifdef __cplusplus
}
#endif

#endif /* NMEA_PARSER_H */
