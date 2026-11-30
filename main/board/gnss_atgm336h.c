/**
 * @file    gnss_atgm336h.c
 * @brief   L1 板级外设层：ATGM336H-5N31 GNSS 模块驱动（UART1 / NMEA 0183）
 *
 * 分层职责（重构后）：
 *   本文件只做"板级"的事——收字节、拼行、调用解析器、维护导航状态、
 *   发布对外快照、校准系统时钟、打日志。
 *   纯解析逻辑（切分/经纬度/UTC/日期/纪元秒）已移入中间层 nmea_parser.c，
 *   因此可以离线单测，本文件也不再包含任何字符串解析细节。
 *
 * 数据流：模块每秒输出一组 NMEA（GGA/RMC/GSA/GSV/ZDA），9600 8N1。
 * 室内无星时定位质量为 0、卫星数为 0，但语句照常输出——
 * "有数据"证明链路通，"有定位"才需要室外。
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "app_config.h"
#include "board_pins.h"
#include "nmea_parser.h"
#include "time_service.h"
#include "gnss_atgm336h.h"

#define GNSS_UART        UART_NUM_1
#define GNSS_RX_BUF      2048
#define GNSS_STACK       3584
#define GNSS_PRIO        2

#define RAW_DUMP_MAX     6      /* 启动时打印前 N 条原始语句 */
#define REPORT_PERIOD_US (5 * 1000 * 1000)

/* 解析出来的导航状态（只在 gnss_task 内使用） */
typedef struct {
    int    fix_quality;      /* GGA 字段6：0=无效 1=GPS 2=DGPS 4=RTK */
    int    sats_used;        /* GGA 字段7：参与定位的卫星数 */
    int    sats_in_view;     /* GSV：可见卫星数（GPS + 北斗） */
    int    sats_gps;         /* GPGSV 报告的 GPS 可见数 */
    int    sats_bd;          /* BDGSV 报告的北斗可见数 */
    int    gsa_fix;          /* GSA 字段2：1=未定位 2=2D 3=3D */
    bool   rmc_valid;        /* RMC 字段2：A=有效 V=无效 */
    double lat, lon, alt;
    float  hdop;             /* GGA 字段8：水平精度因子 */
    float  speed_mps;        /* RMC 字段7：速度（节 ×0.514444 转 m/s） */
    float  course_deg;       /* RMC 字段8：地面航向，度真北 */
    bool   has_gga, has_rmc;

    /* UTC 时间：时间与日期来自不同语句（GGA 只有时间，RMC/ZDA 两者都有），
     * 所以分开记，两者都到齐才算 time_valid */
    bool   has_time, has_date;
    int    t_hour, t_min, t_sec;
    int    t_year, t_mon, t_day;
} nav_state_t;

static nav_state_t s_nav;
static uint32_t    s_cnt_gga, s_cnt_rmc, s_cnt_gsv, s_cnt_gsa, s_cnt_zda, s_cnt_txt, s_cnt_other;

/* 天线状态：ATGM336H 通过 $GPTXT,01,01,02,ANTSTATUS=xxx 报告
 * OK=正常 / OPEN=开路(天线没接或线断) / SHORT=短路。这是判断天线
 * 是否真正接好的唯一直接依据，比看卫星数可靠得多。 */
static char     s_ant_status[24] = "?";
static int      s_gsv_snr_max;      /* 本轮 GSV 里最强的信噪比（dB-Hz） */
/* GPS 与北斗各自成批上报，SNR 必须分开统计再取最大：若共用一个累加器，
 * 北斗那批的 0 会把 GPS 的 40 冲掉，反过来也一样。 */
static int      s_snr_gps;
static int      s_snr_bd;

/* ---- 对外快照：gnss_task 写、UI 任务读，用临界区保护 ---- */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static gnss_fix_t   s_pub;

static void publish_fix(void)
{
    taskENTER_CRITICAL(&s_mux);
    s_pub.fix_valid    = (s_nav.fix_quality > 0) || s_nav.rmc_valid;
    s_pub.fix_quality  = s_nav.fix_quality;
    s_pub.sats_used    = s_nav.sats_used;
    s_pub.sats_in_view = s_nav.sats_in_view;
    s_pub.snr          = s_gsv_snr_max;
    s_pub.lat          = s_nav.lat;
    s_pub.lon          = s_nav.lon;
    s_pub.alt          = (float)s_nav.alt;
    s_pub.hdop         = s_nav.hdop;
    s_pub.speed_mps    = s_nav.speed_mps;
    s_pub.course_deg   = s_nav.course_deg;
    s_pub.time_valid   = s_nav.has_time && s_nav.has_date;
    s_pub.utc_year     = s_nav.t_year;
    s_pub.utc_mon      = s_nav.t_mon;
    s_pub.utc_day      = s_nav.t_day;
    s_pub.utc_hour     = s_nav.t_hour;
    s_pub.utc_min      = s_nav.t_min;
    s_pub.utc_sec      = s_nav.t_sec;
    s_pub.update_seq++;
    taskEXIT_CRITICAL(&s_mux);
}

void gnss_get_fix(gnss_fix_t *out)
{
    if (!out) {
        return;
    }
    taskENTER_CRITICAL(&s_mux);
    *out = s_pub;
    taskEXIT_CRITICAL(&s_mux);
}

/* 时间与日期都齐了才校准系统时钟；之后由内部计时器走时 */
static void sync_system_time(void)
{
    if (!s_nav.has_time || !s_nav.has_date) {
        return;
    }
    int64_t sec = nmea_days_from_civil(s_nav.t_year, s_nav.t_mon, s_nav.t_day) * 86400
                + (int64_t)s_nav.t_hour * 3600
                + (int64_t)s_nav.t_min * 60
                + s_nav.t_sec;
    struct timeval tv = { .tv_sec = (time_t)sec, .tv_usec = 0 };
    settimeofday(&tv, NULL);

    /* 同时喂给时间服务：GNSS 是优先级最低的来源，只在没有 SNTP/PPS 时
     * 起作用，负责"冷启动先给个大概时间"。time_service 内部会做去抖，
     * 偏差不足 1 秒时不会重设锚点。 */
    time_service_set_unix(sec, TIME_SRC_GNSS);
}

static void parse_line(char *line)
{
    nmea_sentence_t s;
    if (!nmea_split(line, &s)) {
        return;
    }
    const char *type = s.type;

    if (strcmp(type, "GGA") == 0) {
        s_cnt_gga++;
        s_nav.has_gga = true;
        if (s.count > 9) {
            s_nav.fix_quality = atoi(s.field[6]);
            s_nav.sats_used   = atoi(s.field[7]);
            if (s.count > 8 && s.field[8][0]) {
                s_nav.hdop = atof(s.field[8]);   /* P7 G-03 采纳门限用 */
            }
            double v;
            if (s.field[2][0] && nmea_to_deg(s.field[2], s.field[3], &v)) {
                s_nav.lat = v;
            }
            if (s.field[4][0] && nmea_to_deg(s.field[4], s.field[5], &v)) {
                s_nav.lon = v;
            }
            s_nav.alt = atof(s.field[9]);
        }
        /* 字段1：UTC 时间（无日期） */
        if (s.count > 1 &&
            nmea_parse_utc(s.field[1], &s_nav.t_hour, &s_nav.t_min, &s_nav.t_sec)) {
            s_nav.has_time = true;
            sync_system_time();
        }
        publish_fix();

    } else if (strcmp(type, "RMC") == 0) {
        s_cnt_rmc++;
        s_nav.has_rmc = true;
        if (s.count > 2) {
            s_nav.rmc_valid = (s.field[2][0] == 'A');
        }
        /* 字段7：速度（节，×0.514444 转 m/s，勿直接塞）；字段8：航向真北 */
        if (s.count > 8) {
            if (s.field[7][0]) {
                s_nav.speed_mps = atof(s.field[7]) * 0.514444f;
            }
            if (s.field[8][0]) {
                s_nav.course_deg = atof(s.field[8]);
            }
        }
        /* 字段1：UTC 时间；字段9：日期 ddmmyy */
        if (s.count > 1 &&
            nmea_parse_utc(s.field[1], &s_nav.t_hour, &s_nav.t_min, &s_nav.t_sec)) {
            s_nav.has_time = true;
        }
        if (s.count > 9 &&
            nmea_parse_date_ddmmyy(s.field[9], &s_nav.t_year, &s_nav.t_mon, &s_nav.t_day)) {
            s_nav.has_date = true;
        }
        sync_system_time();
        publish_fix();

    } else if (strcmp(type, "ZDA") == 0) {
        /* $--ZDA,hhmmss.ss,dd,mm,yyyy,ltzh,ltzn —— 时间与日期在同一句里 */
        s_cnt_zda++;
        if (s.count > 4 &&
            nmea_parse_utc(s.field[1], &s_nav.t_hour, &s_nav.t_min, &s_nav.t_sec)) {
            s_nav.has_time = true;
            if (strlen(s.field[2]) == 2 && strlen(s.field[3]) == 2 && strlen(s.field[4]) == 4) {
                int dd = atoi(s.field[2]);
                int mm = atoi(s.field[3]);
                int yy = atoi(s.field[4]);
                if (nmea_date_valid(yy, mm, dd)) {
                    s_nav.t_year   = yy;
                    s_nav.t_mon    = mm;
                    s_nav.t_day    = dd;
                    s_nav.has_date = true;
                }
            }
            sync_system_time();
            publish_fix();
        }

    } else if (strcmp(type, "GSA") == 0) {
        s_cnt_gsa++;
        if (s.count > 2) {
            s_nav.gsa_fix = atoi(s.field[2]);
        }

    } else if (strcmp(type, "GSV") == 0) {
        s_cnt_gsv++;
        if (s.count > 3) {
            int n = atoi(s.field[3]);
            /* GPS 与北斗分开记再相加：原来直接覆盖，BDGSV 排在 GPGSV 之后，
             * 若北斗可见数为 0 就把 GPS 的数字冲掉了，日志显示 0 颗但实际有星。 */
            if (s.talker[0] == 'B') {
                s_nav.sats_bd = n;
            } else {
                s_nav.sats_gps = n;
            }
            s_nav.sats_in_view = s_nav.sats_gps + s_nav.sats_bd;
        }
        /* 每组卫星 4 个字段：PRN, 仰角, 方位, SNR(可为空)。
         * SNR 是判断"天线到底有没有收到信号"的直接证据 ——
         * 可见卫星数可能因为报文序号被覆盖而失真，SNR 为 0 才是真没信号。 */
        /* 本条序号 == 1 表示新一批开始，先重置该星座的统计值，
         * 这样信号变差时数值能降下来，而不是永远停在历史最大值 */
        if (s.count > 2 && atoi(s.field[2]) == 1) {
            if (s.talker[0] == 'B') {
                s_snr_bd = 0;
            } else {
                s_snr_gps = 0;
            }
        }
        for (int i = 4; i + 3 < s.count && i < NMEA_MAX_FIELDS; i += 4) {
            int snr = atoi(s.field[i + 3]);
            if (s.talker[0] == 'B') {
                if (snr > s_snr_bd) {
                    s_snr_bd = snr;
                }
            } else {
                if (snr > s_snr_gps) {
                    s_snr_gps = snr;
                }
            }
        }
        s_gsv_snr_max = (s_snr_gps > s_snr_bd) ? s_snr_gps : s_snr_bd;
        publish_fix();             /* 卫星数/SNR 变了，立刻让 UI 看到 */

    } else if (strcmp(type, "TXT") == 0) {
        s_cnt_txt++;
        /* 实测中科微 ATGM336H 的格式是 $GPTXT,01,01,01,ANTENNA OK
         * （注意不是 u-blox 风格的 ANTSTATUS=OK，且原文带空格）。
         * 两种都认，避免以后换模块又猜错。 */
        for (int i = 0; i < s.count && i < NMEA_MAX_FIELDS; i++) {
            const char *f = s.field[i];
            if (strncmp(f, "ANTENNA", 7) == 0) {
                const char *v = f + 7;
                while (*v == ' ') { v++; }
                snprintf(s_ant_status, sizeof(s_ant_status), "%s", (*v ? v : "?"));
                break;
            }
            if (strncmp(f, "ANTSTATUS", 9) == 0) {
                const char *eq = strchr(f, '=');
                snprintf(s_ant_status, sizeof(s_ant_status), "%s", eq ? eq + 1 : "?");
                break;
            }
        }

    } else {
        s_cnt_other++;
    }
}

#if GEO_NMEA_INJECT
/* ---- 测试注入（P1 防丢室内验收专用）----
 * UDP 收到的 NMEA 语句经队列转投 gnss 任务上下文再 parse_line：
 * parse_line 对 s_nav 是单写者假设（原本只有 UART 任务写），
 * 跨任务直调会有并发写竞争，所以入队换上下文，顺带天然限流。 */
#define INJ_LINE_LEN   128
#define INJ_QUEUE_DEPTH 8
static QueueHandle_t s_inj_q;

void gnss_inject_nmea(const char *line)
{
    if (s_inj_q == NULL || line == NULL || line[0] != '$') {
        return;
    }
    char copy[INJ_LINE_LEN];
    strncpy(copy, line, sizeof(copy) - 1);
    copy[sizeof(copy) - 1] = '\0';
    (void)xQueueSend(s_inj_q, copy, 0);     /* 满则丢弃：测试流 1Hz 不会满 */
}
#endif /* GEO_NMEA_INJECT */

static void gnss_task(void *arg)
{
    static char line[128];
    int         line_len = 0;
    uint8_t     buf[256];

    uint32_t bytes_total = 0;
    uint32_t nmea_total  = 0;
    int      raw_left    = RAW_DUMP_MAX;

    int64_t t_start     = esp_timer_get_time();
    int64_t last_report = t_start;
    bool    no_data_warned = false;

    printf("[GNSS] UART1 ready: %d 8N1, RX=GPIO%d(<-模块TX) TX=GPIO%d(->模块RX)\n",
           BOARD_GNSS_BAUDRATE, BOARD_GNSS_RX_GPIO, BOARD_GNSS_TX_GPIO);

    while (1) {
        int n = uart_read_bytes(GNSS_UART, buf, sizeof(buf), pdMS_TO_TICKS(200));
        if (n > 0) {
            bytes_total += (uint32_t)n;
            for (int i = 0; i < n; i++) {
                char c = (char)buf[i];
                if (c == '\r' || c == '\n') {
                    if (line_len > 0) {
                        line[line_len] = '\0';
                        if (line[0] == '$') {
                            nmea_total++;
                            if (raw_left > 0) {
                                printf("[GNSS] RAW %s\n", line);
                                raw_left--;
                            }
                            parse_line(line);
                        }
                        line_len = 0;
                    }
                } else if (line_len < (int)sizeof(line) - 1) {
                    line[line_len++] = c;
                }
            }
        }

#if GEO_NMEA_INJECT
        /* 注入语句排水：换到本任务上下文解析（见 s_inj_q 注释） */
        char inj[INJ_LINE_LEN];
        while (s_inj_q != NULL && xQueueReceive(s_inj_q, inj, 0) == pdTRUE) {
            printf("[GNSS] INJ %s\n", inj);
            parse_line(inj);
        }
#endif

        int64_t now = esp_timer_get_time();

        /* 长时间零字节 —— 多半是接线或波特率问题，只提示一次 */
        if (!no_data_warned && (now - t_start) > 10 * 1000 * 1000 && bytes_total == 0) {
            printf("[GNSS] 10 秒内未收到任何字节，检查：\n");
            printf("[GNSS]   1) 模块 TX 是否接到 GPIO%d（不是 GPIO%d）\n",
                   BOARD_GNSS_RX_GPIO, BOARD_GNSS_TX_GPIO);
            printf("[GNSS]   2) 模块 VCC 是否 3.3~5V、GND 是否共地\n");
            printf("[GNSS]   3) 模块默认波特率是否 9600（已按 9600 接收）\n");
            no_data_warned = true;
        }

        if (now - last_report >= REPORT_PERIOD_US) {
            last_report = now;
            if (nmea_total == 0) {
                printf("[GNSS] +%llds: rx=%uB  nmea=0  -- 无有效语句 --\n",
                       (long long)((now - t_start) / 1000000), (unsigned)bytes_total);
            } else {
                char ts[40] = "--";
                if (s_nav.has_time && s_nav.has_date) {
                    snprintf(ts, sizeof(ts), "%04d-%02d-%02d %02d:%02d:%02d UTC",
                             s_nav.t_year, s_nav.t_mon, s_nav.t_day,
                             s_nav.t_hour, s_nav.t_min, s_nav.t_sec);
                } else if (s_nav.has_time) {
                    snprintf(ts, sizeof(ts), "--:--:-- %02d:%02d:%02d (无日期)",
                             s_nav.t_hour, s_nav.t_min, s_nav.t_sec);
                }
                printf("[GNSS] +%llds: rx=%uB nmea=%u (GGA=%u RMC=%u GSA=%u GSV=%u ZDA=%u TXT=%u) | "
                       "fix=%d gsa=%d sats=%d/%d(gps=%d bd=%d) snr=%d ant=%s | "
                       "lat=%.6f lon=%.6f alt=%.1fm | time=%s\n",
                       (long long)((now - t_start) / 1000000), (unsigned)bytes_total,
                       (unsigned)nmea_total, (unsigned)s_cnt_gga, (unsigned)s_cnt_rmc,
                       (unsigned)s_cnt_gsa, (unsigned)s_cnt_gsv, (unsigned)s_cnt_zda,
                       (unsigned)s_cnt_txt,
                       s_nav.fix_quality, s_nav.gsa_fix,
                       s_nav.sats_used, s_nav.sats_in_view,
                       s_nav.sats_gps, s_nav.sats_bd,
                       s_gsv_snr_max, s_ant_status,
                       s_nav.lat, s_nav.lon, s_nav.alt, ts);
                /* 不在这里清零：清零后到下一条 GSV 之间，UI 会读到 0 造成闪动。
                 * 改为每批 GSV 的第一条（序号=1）时按星座重置，见 GSV 分支。 */
            }
        }
    }
}

esp_err_t gnss_init(void)
{
    const uart_config_t cfg = {
        .baud_rate  = BOARD_GNSS_BAUDRATE,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(GNSS_UART, GNSS_RX_BUF, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        printf("[GNSS] uart_driver_install 失败: %s\n", esp_err_to_name(err));
        return err;
    }

    err = uart_param_config(GNSS_UART, &cfg);
    if (err != ESP_OK) {
        printf("[GNSS] uart_param_config 失败: %s\n", esp_err_to_name(err));
        return err;
    }

    err = uart_set_pin(GNSS_UART,
                       BOARD_GNSS_TX_GPIO, BOARD_GNSS_RX_GPIO,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        printf("[GNSS] uart_set_pin 失败: %s\n", esp_err_to_name(err));
        return err;
    }

    /* 丢掉上电期间可能残留在 FIFO 里的半截数据 */
    uart_flush_input(GNSS_UART);
    return ESP_OK;
}

esp_err_t gnss_start(void)
{
#if GEO_NMEA_INJECT
    s_inj_q = xQueueCreate(INJ_QUEUE_DEPTH, INJ_LINE_LEN);
    if (s_inj_q == NULL) {
        printf("[GNSS] 注入队列创建失败（注入功能停用，接收链不受影响）\n");
    }
#endif
    BaseType_t ok = xTaskCreatePinnedToCore(gnss_task, "gnss", GNSS_STACK,
                                            NULL, GNSS_PRIO, NULL, 0);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
