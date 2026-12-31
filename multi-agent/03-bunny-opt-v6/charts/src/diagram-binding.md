# Space Bunny V6 — Diagram Binding (`tech-diagram`)

Style family: MiniMax Sketch (`sketch`) for architecture + MiniMax Engineering (`--style minimax`) for quantitative charts & scoreboard.
Source of truth: `summary_sanitized_v6_opt.json` & `article_zh.md` (`seteiro/code-test`, `multi-agent/03-bunny-opt-v6`).

## Shared Palette & Role Binding

| Concept / Series | Token | Role |
| --- | --- | --- |
| 编排层旗舰大脑 / 帕累托前沿 / C11 核心加速 / 裸跑异常高耗 | `C.coral` | Primary focal accent |
| 海外高阶对照组 / Python 半场 / 100% 空载统一复测 / 省流之星 | `C.azure` | Secondary series / reference |
| 精英参考解均值 / 0/1 隐藏对抗正确性门禁 | `C.iris` | Verification & reference tier |
| 国产常规组 / 隔离沙箱零思考执行器 / 正向刷新纪录轮次 | `C.glacier` | Runtime sandbox / positive progress |
| 退化自动 git 回滚保底 / `GLM-5.4 [high]` 档位说明 | `C.warn` | Soft threshold / rollback safety net |
| 改崩失败路径 / 未恢复失败轮次 | `C.error` | Failure / rollback trigger |
| 无大脑裸跑基线 `Solo DS-V4.1-Flash [off]` / 背景陪衬 | `C.flow` / `C.neutral` | Baseline & neutral peers |

## Figures

| # | File | Question it answers | Kind | Style | Sections |
| --- | --- | --- | --- | --- | --- |
| 1 | `diagram_bunny_v6_arch` | Space Bunny V6 如何靠零思考执行器 + 实测耗时反馈 + 自动 git 回滚封死考场漏洞？ | Architecture / Agent loop | `sketch` | §一 |
| 2 | `chart1_pareto_speedup_cost_v6` | 8 大旗舰大脑 vs 无大脑裸跑，谁站在加速比 × 成本的全局帕累托前沿？ | Scatter / Pareto | `minimax` | 引言, §三.3 |
| 3 | `table_scoreboard_v6` | 36/36 全员过关的 100% 空载终极总榜（含分项耗时与账单）是多少？ | Scoreboard matrix | `minimax` | §二 |
| 4 | `chart2_task_heatmap_speedup_v6` | 9 组大脑在 2 道 Python vs 2 道 C11 题上如何分化？为什么 C11 半场拉出最大代差？ | Heatmap + Grouped bar | `minimax` | §二, §三.2 |
| 5 | `chart3_iter_trajectory_v6` | 实测反馈 + git 自动回滚如何在 R2/R3 带来零倒扣跃升并拦截 32 次重构退化？ | Dumbbell + Stacked bar | `minimax` | §三.4 |
| 6 | `chart4_tokens_billing_v6` | 7.4 亿 Token 和 $43.99 都花在哪了？为什么加一个大脑反而比纯裸跑更省钱？ | Paired stacked bar | `minimax` | §三.1 |
