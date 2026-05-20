# CSP 模式调试笔记（YH052 + SOEM）

> 文件：`samples/test/csp_test/csp_test.c`
> 目标：用 SOEM 主站让 YH052 关节模组在 **CSP（Cyclic Synchronous Position, 0x6060=8）** 下平滑转一个小角度。
> 现象演进：**完全不动 → 进入 OP 但电机不转 → 会动但剧烈反复抖动 → 平稳到位**。
>
> 本文按时间顺序整理调试过程的"踩坑—假设—验证—结论"四元组，便于后续 CSP 接入新驱动时复用。

---

## 1. 起点：从 PP（ec_sample）迁到 CSP

`ec_sample` 已经能在 PP（Profile Position, mode=1）下正确驱动多轴，于是把它"原样"改成 CSP：

- `0x6060 = 8`
- 周期写 `0x607A`（Target position）
- 其它 CiA402 状态机不变

结果：**状态机正常推进到 Operation enabled，但电机一动不动**。

### 1.1 失败假设排查

| # | 假设 | 验证手段 | 结论 |
|---|---|---|---|
| 1 | 没进入 CSP | 读 `0x6061 ModeDisp` | =8 ✓，CSP 已生效 |
| 2 | CW 没拉到 0x000F | TICK 打印 CW | =0x000F ✓ |
| 3 | Target 没写出 | 抓包 + dump outputs | 写出正确 ✓ |
| 4 | Sync0 没开 | 看 `ecx_dcsync0(..., FALSE, 0, 0)` | **× 命中** |
| 5 | 插补周期未声明 | 读 `0x60C2:01/02` | **× 默认未必匹配** |

### 1.2 修复 1：CSP 必需的同步与插补设置

```c
// PRE-OP 阶段 PO2SOconfig 内
ecx_SDOwrite(&ctx, slave, 0x6060, 0,    sizeof(int8_t),  &mode8);
ecx_SDOwrite(&ctx, slave, 0x60C2, 0x01, sizeof(uint8_t), &ip_time = 1);   // 1
ecx_SDOwrite(&ctx, slave, 0x60C2, 0x02, sizeof(int8_t),  &ip_index = -3); // 10^-3 s

// configdc 之后
ecx_dcsync0(&ctx, s, TRUE, CYCLE_NS /*1000000*/, 0);
```

> **教训**：CSP 与 PP 最大区别——CSP 必须 DC Sync0 + 60C2 插补周期一致；不开 Sync0 时大量驱动会"看见 mode=8 但忽略 607A"。

---

## 2. 电机依然不动：使能前 607A 必须跟随 6064

`SW=0x1237 / ModeDisp=8`，但 `0x6062 (Position demand) = 0`，`pos` 完全不变。

YH052（以及 EtherCAT 驱动里的 Elmo / 汇川 / Inovance / 部分国产驱动）的实现要求：

> **进入 Operation enabled 之前，主站必须每个 PDO 周期把 `0x607A = 0x6064`，否则使能瞬间驱动认为"目标位置 ≠ 实际位置"，进入跟随抑制状态。**

### 2.1 修复 2：使能前持续跟随

把原来 `bringup` 里"500ms 一次性预填 outputs"的写法，改成 **500 个周期循环**，每周期：

```c
int32_t pos = read_i32_from_pdo(inputs + TX_POS);
write_i32_to_pdo(outputs + RX_TARGET, pos);   // 让 607A 持续 = 6064
out[RX_CW] = 0x06; out[RX_MODE] = MODE_CSP;
osal_usleep(CYCLE_NS / 1000);
```

之后再切到 OP、走 CiA402。**电机开始动了**——但是剧烈反复抽动。

> **教训**：CSP 的"使能前跟随"是**周期性约束**，不是一次性预填。任何 1 个 PDO 帧的 607A ≠ 6064 都可能触发驱动的内部保护。

---

## 3. 会动但剧烈抖动：失败的几次尝试

观察：电机在目标方向上做高频小幅振动，伴随偶尔大幅反向跳动。`pos` 时常被钉死在 `base_pos ± 5 counts`，与 `tgt` 差几百万 counts。

### 3.1 失败尝试 A：单纯调慢轨迹

把 `TARGET_DEG=30 / MOVE_DURATION_S=4`（线性 4369k counts 在 4s 内插补，约 1100 counts/ms）→ `TARGET_DEG=2 / 20s`（约 14.5 counts/ms）。

- 现象：抖动频率/幅度变小但没有消失，电机仍发出抽搐声。
- 结论：轨迹平均速度本身不是根因。

### 3.2 失败尝试 B：换 S 曲线 + 限超前量

加 smoothstep `s = p²(3-2p)`，再加 `MAX_TARGET_LEAD_COUNTS = 50000` 把 `tgt - pos` 钳住。

- 现象：抖动**完全没改善**。
- 结论：曲线形状/超前量不是根因；驱动看到的不是"过激的目标"，而是"高频脏目标"。

### 3.3 失败尝试 C：怀疑前馈

把 RxPDO 从 7B 扩成 13B 加 `60B1 / 60B2`，每周期写 0。

- 一些参考资料（汇川手册）确实要求 RxPDO **必须包含** 60B1/60B2，否则映射 reject。
- YH052 不强制这条，但补上后**至少不会因为 mapping 失败而 fallback**。
- 结论：这是必要的"卫生"修改，但不是抖动根因。

---

## 4. 找到真根因：主线程轨迹生成与 RT 线程不同步

把 `LOG_DIV` 调小后看到关键证据：

- `tgt` 在两个相邻 TICK 之间增量从来不是稳定的"步×N"，而是 0×、1×、2× 交替。
- `pos` 从 `9045388` 长期被钉住，`final_target=13414459`，最后突然反向跳到 `7778361`（典型驱动"内部累积→放开"行为）。

### 4.1 机制还原

```
RT 线程：  osal_monotonic_sleep 1ms ────┬── send PDO ──┬── send PDO ──┬── send PDO
                                       │              │              │
主线程：   osal_usleep(1000us) ≈ 1.5ms  写 outputs    （没轮到）     写 outputs
                                                                     ↑
                                            前一帧 outputs[Target] 被重复发送
```

- Linux 普通线程 `osal_usleep(1000us)` 实际抖动 1.0–3.0 ms。
- RT 1ms 周期里，有时 outputs 没被主线程更新 → 同一个 Target 连发两帧（Δ=0）；有时主线程跑了两次 → 下一帧 Target 跳 2× 步长。
- CSP 驱动按 1ms 周期对 607A 一阶差分得速度命令 → 速度命令变成 `0,0,2v,0,2v,0,…` 锯齿 → 速度环把它当成高频指令噪声 → **电机表现为反复抽搐**。
- 同时主线程 4 字节 `Target` 的逐字节写入与 RT 的 `ecx_send_processdata` 存在撕裂窗口，偶发"半新半旧"目标，叠加加剧。

> **教训**：CSP 模式下，**每个 PDO 帧的 607A 步长必须严格一致**。任何抖动或丢更新都会被驱动当成"指令异常"。

### 4.2 修复 3（最终方案）：把 axis_step 搬进 RT 线程

```c
OSAL_THREAD_FUNC_RT ecatthread(void) {
   ...
   while (1) {
      osal_monotonic_sleep(&ts);
      cycle++;
      ecx_receive_processdata(...);
      ecx_mbxhandler(...);
      if (run_axes) {
         /* 每个 PDO 周期恰好推进 1 步轨迹 */
         for (a) axis_step(&g_axes[a], sync_trigger, a, cycle);
      }
      ecx_send_processdata(...);
   }
}
```

同时：

- 轨迹进度改用 `step = cycle - sync_cycle` 作为时间基（不是调用次数）。
- `g_axes[]` 提升到全局，加 `volatile int run_axes` 标志。
- 主线程 `run_motion` 简化为 10ms 轮询 `reached_logged` 的等待者，不再产生时序压力。

效果：抖动消失，电机平滑插补到目标。

---

## 5. 当前文件关键参数与结构

```c
#define ENC_BITS         19
#define GEAR_RATIO       100
#define TARGET_DEG       2          // 输出端目标角度
#define MOVE_DURATION_S  20         // 走完时长
#define CYCLE_NS         1000000    // RT 周期 = DC Sync0 = 60C2 = 1ms
#define CSP_STEPS        ((MOVE_DURATION_S * 1e9LL) / CYCLE_NS)
#define MAX_TARGET_LEAD_COUNTS 50000
```

PDO 布局：

| 方向 | 索引 | 子项 | 偏移 | 大小 |
|---|---|---|---|---|
| RxPDO 0x1600 | 0x6040 | CW              | 0  | 2 |
|              | 0x607A | Target Pos      | 2  | 4 |
|              | 0x60B1 | Velocity Offset | 6  | 4 |
|              | 0x60B2 | Torque Offset   | 10 | 2 |
|              | 0x6060 | Mode            | 12 | 1 |
| TxPDO 0x1A00 | 0x6041 | SW              | 0  | 2 |
|              | 0x6064 | Actual Pos      | 2  | 4 |
|              | 0x606C | Actual Vel      | 6  | 4 |
|              | 0x6062 | Pos Demand      | 10 | 4 |
|              | 0x60F4 | Following Err   | 14 | 4 |
|              | 0x603F | Error Code      | 18 | 2 |
|              | 0x6061 | Mode Display    | 20 | 1 |

---

## 6. 可复用的 CSP 接入清单

按这个顺序加，在新驱动上一般一次过：

- [ ] **PRE-OP 内**写 `0x6060 = 8`、`0x60C2:01 = 1`、`0x60C2:02 = -3`。
- [ ] **`ecx_configdc` 之后**对所有 `hasdc` 从站调用 `ecx_dcsync0(slave, TRUE, CYCLE_NS, 0)`。
- [ ] RxPDO 至少包含 **CW + 607A + 60B1 + 60B2 + 6060**（部分驱动强制）。
- [ ] **使能前**每个周期都把 `0x607A = 当前 0x6064`，持续到 SW 出现 `0x0027`。
- [ ] **轨迹生成必须放进 RT 线程**，与 `receive_processdata` / `send_processdata` 同线程顺序执行：
  - 每个 PDO 帧恰好推进 1 步；
  - outputs 写入与发送之间无第二个线程介入；
  - 轨迹进度用 RT 的 `cycle++` 作为时间基。
- [ ] 主循环不要用 `osal_usleep(1ms)` 模拟 RT 周期；让主线程做毫秒级以上的轮询/状态机即可。
- [ ] 调试时 TxPDO 加映 `0x6062` 与 `0x60F4`，可第一时间区分"驱动没采纳目标"还是"驱动跟不上目标"。

---

## 7. 失败经验小结（避免重蹈）

1. **不开 Sync0 跑 CSP**：状态会到 OP，ModeDisp=8，但电机不动。
2. **使能前只预填一次 607A=6064**：使能瞬间被钉住或抽动。
3. **RxPDO 缺 60B1/60B2**：部分驱动 SDO 写入会报错或运行时拒收 607A。
4. **轨迹生成在主线程 + `osal_usleep` 模拟 1ms**：Linux 非 RT 线程抖动直接打穿驱动 1ms 插补 → 电机抽搐。
5. **靠改轨迹形状/超前量"修"抖动**：症状治标不治本，根因是 PDO 周期级的指令一致性。
6. **`printf` 放进 RT 线程**：可接受但有偶发阻塞，建议生产代码用环形 buffer + 主线程消费。

---

## 8. 一次到位的成功记录

最终生效配置：

- `TARGET_DEG=2, MOVE_DURATION_S=20`
- smoothstep S 曲线 + `MAX_TARGET_LEAD_COUNTS=50000`
- 轨迹生成在 RT 线程
- 使能前 500 周期持续跟随
- DC Sync0 = 60C2 = 1ms

构建：

```bash
cmake -S . -B build && cmake --build build --target csp_test -j2
```

运行：

```bash
sudo ./build/samples/test/csp_test/csp_test enp0s31f6
```

可观察 `log/csp_test_*.log`，关键 TICK 行 `pos` 应平滑追踪 `tgt`，`ferr` ≤ 数百 counts，`Target Reached` 在 `cycle ≈ sync_cycle + CSP_STEPS` 附近触发。
