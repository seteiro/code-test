# 复盘：Bunny 架构下更换旗舰大脑后的 Benchmark 失准问题（Space Bunny V4 Postmortem）

> **⚠️ 重要声明 / Notice**：这是一篇**评测失准工程复盘（Postmortem）**，而非有效的旗舰大脑排行榜。本目录公开保存全部 8 组 × 4 题 = 32 轮实测（`220.44M` Token，官网等效 `$30.04 / ¥216.30`）的脱敏汇总数据、4 张高清分析图表与复现绘图脚本，用于记录并剖析多智能体 Benchmark 设计中的 4 个典型翻车陷阱。
>
> 完整中文复盘长文见：[article_zh.md](./article_zh.md) ｜ 脱敏汇总原始数据见：[results/summary_sanitized_v4_8arms.json](./results/summary_sanitized_v4_8arms.json)

---

## 1. 失准现象一览（8 组大脑 × 固定 `DS-V4.1-Flash [MAX]`，32/32 有效完赛）

### 100 分质量 × 成本帕累托前沿（反直觉的“自对照独霸最优”）

![帕累托前沿](./charts/chart1_pareto_brains_v4.png)

### 开局派单力 (`R1`) × 审校净增益 (`Δ = Final - R1`) 四象限

![开局派单与审校净增益](./charts/chart2_r1_vs_review_lift_v4.png)

### 8 大脑 4 题分项成绩单与耗时 / 代码量

![成绩单与耗时](./charts/chart3_scoreboard_time_v4.png)

### 精确 Token 用量与官网等效 USD / RMB 账单

![Token与账单](./charts/chart4_tokens_billing_v4.png)

---

## 2. 8 组脱敏原始数据汇总

> 所有大脑与固定执行器 `DS-V4.1-Flash` 均实测最高推理档位 `[MAX]`（零降档）。费用按 2026-12 官网标准 API 单价折算（DeepSeek 非峰时口径，`1 USD = 7.20 RMB`）。

| 排名 | 编排层大脑 (`[MAX]`) | 层级 | R1 开局 | Final 终稿 | 审校净增益 `Δ` | 返工次数 | 总 Token | 官网等效费用 (USD / RMB) |
| :---: | :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| 1 | `DS-V4.1-Flash` | 纯小脑自对照 | 88 | **88** | `0` | 3/4 | 24.90M | `$0.98 / ¥7.03` |
| 2 | `Kimi K3.1 Pro` | 国产旗舰 | 87 | **87** | `0` | 3/4 | 22.50M | `$2.40 / ¥17.32` |
| 3 | `Gemini 4 Neon` | 海外旗舰 | 86 | **86** | `0` | 4/4 | 34.04M | `$6.82 / ¥49.10` |
| 4 | `Gemini 4 Carbon` | 海外旗舰 | 87 | **86** | `-1` | 3/4 | 24.94M | `$9.07 / ¥65.32` |
| 5 | `Qwen4-Max` | 国产旗舰 | 84 | **84** | `0` | 2/4 | 17.85M | `$1.61 / ¥11.61` |
| 6 | `GPT-6.3 Astra` | 海外旗舰 | 85 | **83** | `-2` | 4/4 | 37.89M | `$4.67 / ¥33.61` |
| 7 | `GLM-5.4` | 国产旗舰 | 83 | **82** | `-1` | 1/4 | 27.99M | `$2.61 / ¥18.81` |
| 8 | `MiniMax M4` | 现实线锚点 | 79 | **80** | `+1` | 3/4 | 30.33M | `$1.88 / ¥13.50` |

---

## 3. 根因总结（为什么这次 Benchmark 测炸了？）

1. **`TASK.md` 泄露进执行器工作区**：复用 V3 脚手架时 `shutil.copytree` 把完整题干直接拷进了执行器目录，导致 `brief=0B`（大脑超时交白卷）时执行器仍裸考出 `Q1=23/25`、`Q2=24/25`。
2. **执行器地板太高（~85）× 手活天花板太低（~88）**：Q2 `tsan_six_thread_workload` 与 Q4 5 项并发容错测试 8/8 全军覆没，留给大脑的有效区分窗口仅 2～3 分；几千行以内的常规单测正误题已难以区分 2026 年末顶级旗舰大脑。
3. **无 `bash` 盲审 + 无回归回滚**：大脑只能看截断 diff 凭感觉打回，执行器 10 分钟高压盲改且不自动 `git` 回滚，导致 7 大旗舰总审校净增益为 `-3` 分。
4. **`N=1` 随机噪声 × 对数价格轴放大**：前 4 名（`88/87/86/86`）本质统计打平，叠加对数成本轴后在视觉上被放大成“九毛钱自对照碾压 7 大旗舰”的假象。

---

## 4. 一键复现 4 张高清图表

```bash
cd multi-agent/02-bunny-brains-v4-postmortem
python3 scripts/render_charts.py
```

脚本直接读取 `results/summary_sanitized_v4_8arms.json`，在 `charts/` 目录重新生成全部 4 张 300 DPI 中文图表。

---

## 5. 目录结构

```text
02-bunny-brains-v4-postmortem/
├── README.md                                  # 本说明文档
├── article_zh.md                              # 完整中文复盘长文
├── charts/                                    # 4 张 300 DPI 高清中文图表
│   ├── chart1_pareto_brains_v4.png
│   ├── chart2_r1_vs_review_lift_v4.png
│   ├── chart3_scoreboard_time_v4.png
│   └── chart4_tokens_billing_v4.png
├── results/
│   └── summary_sanitized_v4_8arms.json        # 全量 8 组 32 轮脱敏汇总数据
└── scripts/
    └── render_charts.py                       # 可移植图表复现脚本
```
