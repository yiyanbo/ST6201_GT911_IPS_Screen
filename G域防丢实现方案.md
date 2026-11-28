# G 域（定位防丢）实现方案

> 状态：方案已定稿（经跨程序对话 `#51`→`#52` 复核，6 处必修已吸收）
> 基线：M23 / P7 / S7 / D / X（S-02 已由用户排除，不计入任何档）
> 依据：`设计包/05_定位与防丢.md` §5 迁移表、`06_软件架构与接口.md` §2.1 IPC 契约
> 定稿日期：2026-11-28

---

## 0. 边界与基线

- 工作定位：原型升级 + 复刻。G 域（职责三·防丢）属复刻必做，非"不是我的工作"。
- S-02 双缓冲序号：用户已排除（当前硬件刷新无需升级）→ 从 P 档移除，**不计入 M/P/X**。
- 但 S-02 不能静默消失：在复刻说明书「已知偏离」写一条——
  "S-02 双缓冲序号不做；R4-c 由 LVGL 双缓冲 + IPC 队列保证，硬件条件不升级双缓冲"。
- A-02 保留在 M（Cfg 类"可审计"）：代码已实现不等于验收记录存在，附审计记录——
  "判定入参无 yaw，`attitude.c:260-309` 仅用 d_roll/d_pitch 与 XY 角速度"。

---

## 1. DeepSeek `#52` 复核的 6 处必修（已全部吸收）

| # | 必修项 | 吸收到 |
|---|---|---|
| 1 | 漏 `alarm_count`（回半径内连续 2 次 ≤200m 才清 GEO 位）、漏 TILT 位并入 `alarm_src`、漏"失效期间不计数" | §3 迁移表全表 |
| 2 | **NVS 基准点/out_count 不可持久化**（最危险）：只留 `geo_armed`(+`geo_radius` 可选)，base/outcnt/fix_age 全内存态；重启 `armed_valid=0` 等首个有效点重锁 | §4 NVS 语义 |
| 3 | G-04 失效交互：保持最后点 + out_count 冻结 + 30s 标失效；ALARMING+失效保持告警并上报最后位置+失效标记 | §3 迁移表 / §5 接口 |
| 4 | 分层：L3 不反调 L2——`geo_fence_feed(fix)` 传值即可，不再调 `gnss_get_fix()`；链路 tskGnss(L5)→feed(L3)→事件位→app_alarm(L5) | §5 分层 |
| 5 | G-08 从 P2 提到 P1（无漂移过滤则 G-06/G-07 静止/多径场景必误报）；G-09 留 P2 | §6 分批 |
| 6 | A-02 保留 M + 审计记录（见 §0） | §0 |

代码级提醒（同吸收）：
- IPC 契约 `ipc_gnss_fix_t`(48B) 已有 `speed_mps/course_deg`，但板级 `gnss_fix_t` 没有 → HDOP/speed **只补板级结构**，不动 48B 契约。
- RMC 速度单位是**节(knots)**，×0.514444 转 m/s，不可直接塞。
- 命名冲突：`IPC_ALARM_GEOFENCE` 是事件位 BIT1；设计包 `alarm_src` bit0=GEO/bit1=TILT → **写清映射 `alarm_src bit0 → 事件位 BIT1`、`alarm_src bit1 → 事件位 BIT0(TIPOVER)`**，不把事件位值直接当 alarm_src。
- `tskGnss` 现为骨架、`qGnssFix` 无人填 → 接线时一并补，否则 geo_fence 无数据源。

---

## 2. 数据链现状与接线点（一手代码核实）

- `gnss_atgm336h.c` 产出 `gnss_fix_t`：有 lat/lon/fix_quality/sats_used/snr/UTC/update_seq，**无 HDOP、无 speed**。
- GGA 解析索引：`s.field[6]`=质量、`[7]`=卫星、`[9]`=高度 → HDOP=`s.field[8]`。
- RMC 解析：有 `s.field[2]`=状态、`s.field[9]`=日期 → speed=`s.field[7]`（节）、course=`s.field[8]`。
- `ipc_bus.h` 事件位：`IPC_ALARM_TIPOVER=BIT0`、`IPC_ALARM_GEOFENCE=BIT1`、`COMM=BIT2`、`RSVD=BIT3`。
- `ipc_bus.h` 契约：`ipc_gnss_fix_t` 48B 已含 speed_mps/course_deg（qGnssFix/qGeoLoc 元素）。
- `app_alarm.c`（75 行）只订阅 `IPC_ALARM_TIPOVER` 显示倾倒横幅 → 需扩展订阅 GEOFENCE。
- `tasks_boot.c` 的 `tskGnss` 是占位骨架（T_GNSS_STACK=2048），注释写明 P3 迁 NMEA 校验链。

结论：G 域不需从零搭数据链，只补板级 fix 字段 + 新建状态机模块 + 接线。

---

## 3. 三级状态机（照抄设计包 §5，19 条迁移表，不另起）

状态：DISARMED / ARMED / ALARMING（ALARMING 是共态，来源由 `alarm_src` 标记）。

关键变量：`valid_fix` / `armed_valid` / `out_count` / `fix_age` / `arm_wait_timer`(60s) /
`alarm_count` / `alarm_src`(bit0=GEO 可自动清, bit1=TILT 只能人工清)。

| 当前状态 | 事件 | 守卫条件 | 动作 | 次态 | 超时 |
|---|---|---|---|---|---|
| DISARMED | 用户设防 | 无有效定位 | 进 ARMED，`armed_valid=0`，启动 wait | ARMED | 60s |
| DISARMED | 用户设防 | 有有效定位 | 锁基准，`armed_valid=1`，`out_count=0` | ARMED | — |
| ARMED | 定位有效 | `armed_valid=0` 且有效 | 锁基准，`armed_valid=1`，`out_count=0` | ARMED | — |
| ARMED | 定位有效 | `armed_valid=1` 且 ≤200m | `out_count=0`，更新当前点 | ARMED | — |
| ARMED | 定位有效 | `armed_valid=1` 且 >200m | `out_count++`；<5 保持；≥5 告警上报 | ARMED/ALARMING | — |
| ARMED | 定位失效 | `armed_valid=1` | 启 `fix_age`，保持点，不计数；>30s 标失效并提示 | ARMED | 30s |
| ARMED | 定位失效 | `armed_valid=0` 且 wait 超时 | 自动撤防，提示定位不可用 | DISARMED | 60s |
| ARMED | 用户撤防 | — | 清 armed_valid/out_count/基准，停告警 | DISARMED | — |
| ARMED | 倾倒告警 | — | `alarm_src` 置 bit1，上报倾倒事件 | ALARMING | — |
| ALARMING | 定位有效 | ≤200m 且 `alarm_count<2` | `alarm_count++`；≥2 清 `alarm_src bit0`、清 count；src==0 解除 | ALARMING/ARMED | — |
| ALARMING | 定位有效 | >200m | `alarm_count=0`，继续上报位置 | ALARMING | — |
| ALARMING | 定位失效 | — | 保持告警，上报最后位置 + 失效标记 | ALARMING | — |
| ALARMING | 用户撤防 | — | `alarm_src=0`，解除全部，清计数/基准 | DISARMED | — |
| ALARMING | 倾倒告警 | 已在告警态 | `alarm_src` 置 bit1，补充上报 | ALARMING | — |
| ALARMING | 倾倒人工复位 | 角度<25° 且长按≥1.5s | `alarm_src &= ~0x02`；src==0 解除 | ALARMING/ARMED | — |
| 任意态 | 断电恢复 | NVS 上次 DISARMED | 恢复 DISARMED | DISARMED | — |
| 任意态 | 断电恢复 | NVS 上次 ARMED/ALARMING | 恢复 ARMED，`armed_valid=0`，启动 wait | ARMED | 60s |
| 任意态 | OTA 重启 | NVS 上次 DISARMED | 恢复 DISARMED | DISARMED | — |
| 任意态 | OTA 重启 | NVS 上次 ARMED/ALARMING | 恢复 ARMED，`armed_valid=0`，启动 wait | ARMED | 60s |

退出规则：**`alarm_src == 0` 才离开 ALARMING**（倾倒位必须人工复位，防"车还倒着系统自己撤警"）。

---

## 4. NVS 语义（关键：基准点不持久化）

- NVS 只存：`geo_armed`（bool，用户设防意图）、`geo_radius`（uint16，可选，默认 200m）。
- **内存态（不持久化）**：`armed_valid` / `out_count` / `fix_age` / `alarm_count` / `alarm_src` / 基准点 lat/lon。
- 重启/OTA：读 `geo_armed`=true → 恢复 ARMED，`armed_valid=0`，启动 60s wait，**首个有效定位重新锁基准**。
- 理由：若把基准点存 NVS，断电期间被搬动 1km → 上电首点直接 >200m 误报；运输/挪车/OTA 重启同理。符合迁移表 L200/L202。

---

## 5. 新建 L3 `middleware/geo_fence.c/.h`（分层：L3 只被 L5 喂值，不反调 L2）

接口：
| 接口 | 职责 |
|---|---|
| `geo_fence_init()` | 建状态机，读 NVS `geo_armed`/`geo_radius`，恢复态 |
| `geo_fence_feed(const gnss_fix_t *fix)` | 喂定位快照（传值），跑门限 + 状态机；**内部不调 gnss_get_fix()** |
| `geo_fence_arm()/disarm()` | 设防/撤防（设防锁基准） |
| `geo_fence_get_state()` | 供 UI/告警查询（状态 + alarm_src + 失效标记） |
| `geo_fence_fail_reason()` | 区分"未采纳(门限 sats<6/hdop>2)" vs"定位失效(30s)" |
| `geo_fence_tilt_event()` | 倾倒事件入口，置 alarm_src bit1（与姿态域对接） |

数据链（严格单向）：
```
gnss_atgm336h.c(L2) --gnss_get_fix()--> tskGnss(L5) --geo_fence_feed(fix)--> geo_fence(L3)
   --> 置 IPC_ALARM_GEOFENCE 事件位 --> app_alarm(L5) 订阅显示
qGnssFix/qGeoLoc(48B IPC) 仅作 UI 数据源，不作状态机输入
```

门限：`sats_used≥6 && hdop≤2.0` 才采纳；Haversine 基准距离 >200m；`out_count≥5` 告警；回半径连续 2 次清 GEO 位。

---

## 6. 分批

**P1（先做，让防丢跑起来）**：G-03 门限 + G-04 降级 + G-05 状态机 + G-06 确认窗 + G-07 越界 + **G-08 漂移抑制**（从 P2 提前，防静止/多径误报）+ 掉电语义 + NMEA 注入钩子。

**P2（P1 验收后）**：G-09 低速边界（5–15km/h，文档注明）。

---

## 7. 五处接线

1. `gnss_atgm336h.c/.h` → 板级 fix 结构补 `hdop`(GGA 字段8)、`speed_mps`(RMC 字段7 节×0.514444)、`course_deg`(字段8)；不动 48B IPC 契约。
2. `geo_fence.c/.h`（新建）→ 消费传入 fix，输出 `IPC_ALARM_GEOFENCE`，写清 alarm_src↔事件位映射。
3. `app_alarm.c` → 现只订阅 TIPOVER，扩展订阅 GEOFENCE；告警横幅支持"倾倒/越界/双来源"文案。
4. `tasks_boot.c` → `tskGnss` 骨架升级为调用 `geo_fence_feed()`，并填 `qGnssFix`（P3 预留位已就位）。
5. UI 层 → 设防/撤防入口（待定：设置页按钮 or 复用 UDP 9911 命令通道）。

---

## 8. 测试钩子（测试构建专用，不进生产）

- `CONFIG_NMEA_INJECT`：UART0 命令行喂 NMEA 样本 / ring-buffer 替换数据源。
- 室内用注入样本验收 G-01/03/05/06，不必等室外。

---

## 9. P1 验收清单（注入样本可跑）

1. 4 次越界 + 1 次回内（不告警，out_count 归零）
2. 连续 5 次越界（触发告警）
3. 200m 边界（不误报）
4. 30s 定位失效（标失效、不计数、UI 提示）
5. 重启后 ARMED 重锁基准（不误报）
6. TILT 并入 alarm_src（双来源共态，倾倒位只能人工清）

---

## 10. 执行原则（用户规则）

- 先方案、后代码；本方案经用户确认后动代码。
- 改原文件先逐项授权：`gnss_atgm336h.c/.h`、`app_alarm.c`、`tasks_boot.c`、`ipc_bus.h`（如需）。
- 新文件可直接建：`geo_fence.c/.h`、测试钩子。
- 不烧录：所有变更只到构建；烧录前另报固件 + 端口等当次确认。
- 长任务（构建）挂看门狗，每 60s 检查进度。
