# Space Bunny V6：Bunny 架构下更换 8 大旗舰大脑的无封顶性能优化基准

> **36/36 全部通过 0/1 隐藏正确性生死门禁 · 100% 空载 Apple M5 统一顺序复测 · 累计 7.41 亿 Token（官网等效 `$43.99 / ¥316.76`）**
>
> 完整中文长文见：[article_zh.md](./article_zh.md) ｜ 脱敏原始汇总数据见：[results/summary_sanitized_v6_opt.json](./results/summary_sanitized_v6_opt.json) ｜ 全部 36 份最终提交代码见：[submissions/](./submissions/)

---

## 1. 100% 空载终极总榜（AlgoTune / SPEC CPU 几何平均加速比）

![100% 空载终极总榜](./charts/table_scoreboard_v6.png)

### 帕累托前沿（4 题几何平均加速比 × 官网等效账单）

![帕累托前沿](./charts/chart1_pareto_speedup_cost_v6.png)

### 9 组 × 4 题全景热力图

![9 组 × 4 题全景热力图](./charts/chart2_task_heatmap_speedup_v6.png)

### R1 → R2/R3 迭代跃升与自动回滚统计

![迭代跃升与自动回滚](./charts/chart3_iter_trajectory_v6.png)

### 精确 Token 消耗与官网等效 USD / RMB 账单

![Token 与账单](./charts/chart4_tokens_billing_v6.png)

---

## 2. 核心发现摘要

1. **8/8 大脑全员稳压无大脑裸跑**：从裸跑基线 `49.04×` 一路拉开到 #1 `GPT-6.3 Astra [MAX]` 的 **`114.21×`**（超越精英参考优化解 `95.82×` 达 +19%），呈现清晰的海外三强（`82.5×–114.2×`）> 国产五强（`59.4×–69.5×`）> 裸跑基线（`49.0×`）三层梯队。
2. **「加个大脑反而更省钱」**：无大脑裸跑盲试烧掉全场最多的 `174.9M` Token（`$1.39`），接上 `DS-V4.1-Flash [MAX]` 大脑后执行器 Token 锐减 61%（总耗 `67.7M`），总账单反而降到 **`$1.15 / ¥8.3`** 且提速 +32%；`Qwen4-Max [MAX]` 仅用 **`21.0M`** Token（省 88%）。
3. **三点全局帕累托前沿**：`$1.15 DS-V4.1-Flash [MAX]`（极致省钱）→ `$2.33 MiniMax M4 [MAX]`（国产第一 + 爆冷拿下 O3 C11 粒子题全场金牌 `343.6×` / `5.6ms`）→ `$7.88 GPT-6.3 Astra [MAX]`（总榜第一 `114.21×`，比 #2 Carbon `$13.66` 便宜 42% 且快 22%）。
4. **底层硬件越硬，大脑价值越大**：Python 半场裸跑靠常规套路可蹭到 `31.34×`，但 C11 半场裸跑撞死在 `76.75×`，8 大脑全员把 C11 拉到 `142×–255×`（`2×–3.3×` 领先裸跑）。
5. **实测反馈 + 自动 `git` 回滚彻底扭转负优化**：全 9 组 R2/R3 共刷新 **34 次正向纪录**，自动回滚兜底 **32 次激进重构退化**，实现 0 倒扣。

> 档位与口径说明：固定执行器全程锁死 `DeepSeek-V4.1-Flash [--thinking off]`（36/36 实测 0 思考字符）；7 组编排层大脑均为 `[MAX]`，`GLM-5.4` 因 `[MAX]` 触发渠道 16K 思考截断改测 `[high]` 并如实标注；汇率 `1 USD = 7.20 RMB`（DeepSeek 非峰时口径）。

---

## 3. 一键复现图表

```bash
cd multi-agent/03-bunny-opt-v6
python3 scripts/render_charts.py
```

---

## 4. 目录结构

```text
03-bunny-opt-v6/
├── README.md                                  # 本说明文档
├── article_zh.md                              # 完整中文评测正篇
├── charts/                                    # 5 张 300 DPI 高清中文图表与总榜卡片
├── results/
│   └── summary_sanitized_v6_opt.json          # 全量 9 组 36 轮 100% 空载复测脱敏数据
├── scripts/
│   └── render_charts.py                       # 可移植图表复现脚本
├── tasks/                                     # O1–O4 完整题干与初始基线代码
├── specs/                                     # 契约与性能测试规范
├── graders/                                   # 独立隐藏正确性与空载测速评分器
├── solutions/                                 # 精英参考优化解（几何均值 95.82×）
└── submissions/                               # 全部 9 组 × 4 题 = 36 份最终提交源码
```
