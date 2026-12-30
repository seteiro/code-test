# seteiro's code test

**[English](#english) · [中文](#中文)**

---

## English

An open archive of AI coding, systems-engineering, and multi-agent orchestration benchmarks — complete with anonymized tasks, adversarial hidden graders (ASan/UBSan/TSan, OOM fault injection, fuzzing, concurrency replay), 100/100 reference solutions, reproducible harnesses, sanitized raw metrics, and high-resolution charts.

Part of the same open benchmark family as [animation-test](https://github.com/seteiro/animation-test), [hardware-test](https://github.com/seteiro/hardware-test), and [game-test](https://github.com/seteiro/game-test).

### Directory Structure

| Category | Project | Description |
| :--- | :--- | :--- |
| `multi-agent/` | [01-bunny-ifline-v3](./multi-agent/01-bunny-ifline-v3/) | **Space Bunny V3 "If-Line" Benchmark**: Fixed `MiniMax M4 [MAX]` coordinator × 6 executors (`DS-V4.1-Flash`, `Step-3.7-Flash`, `Hy4.1-Flash`, `M3.1-Flash`, `K3.2-Flash`, `M4`) across 4 anonymized systems tasks × 25 hidden checks = 100 pts (baseline `24/100`, reference `100/100`). |
| `multi-agent/` | [02-bunny-brains-v4-postmortem](./multi-agent/02-bunny-brains-v4-postmortem/) | **Space Bunny V4 Postmortem (Benchmark Miscalibration)**: Engineering teardown of swapping 8 `[MAX]` flagship brains above a fixed `DS-V4.1-Flash [MAX]` executor (32/32 runs, `220.44M` tokens, `$30.04 / ¥216.30`), documenting 4 root-cause confounds (`TASK.md` leak, narrow floor/ceiling window, blind review without rollback, `N=1` noise × log-cost distortion) with full sanitized data & charts. |
| `multi-agent/` | [03-bunny-opt-v6](./multi-agent/03-bunny-opt-v6/) | **Space Bunny V6 Uncapped Optimization Efficiency Benchmark**: Fixed non-thinking `DS-V4.1-Flash [off]` executor × 8 flagship brains + solo baseline (`36/36` pass, `740.76M` tokens, `$43.99 / ¥316.76`, 100% idle Apple M5 sequential regrade). `GPT-6.3 Astra [MAX]` leads at `114.21×` geomean (`$7.88`), `MiniMax M4 [MAX]` leads domestic at `69.54×` (`$2.33`) with O3 C11 NEON SIMD gold (`343.6×`), all 8 brains beat solo (`49.04×`). |

> Future coding & multi-agent benchmarks will continue to be archived under top-level categories.

### Acknowledgements

- Huge thanks to the **MiniMax team** and **Shijie (`@Shijie_MiniMax`)** for openly sharing the engineering thinking behind **MiniMax Code / Bunny (Asymmetric Model Coordination)**, which directly inspired this "If-Line" benchmark.
- Huge thanks to **`@JinhuiYuan`** and **`@KissKeQing`** for sparking the V4 brain-swap experiment idea, and to **`@qoder_ai_ide`** for sponsoring generous open-source contributor tokens used across our multi-model runs.

---

## 中文

个人 AI 编程、硬核系统工程与多智能体编排实测归档（代码测试仓库）。

与 [animation-test](https://github.com/seteiro/animation-test)、[hardware-test](https://github.com/seteiro/hardware-test)、[game-test](https://github.com/seteiro/game-test) 同属个人开源实测系列。每个项目均附带**完整脱敏题库、隐藏对抗评分器、100/100 参考解、脱敏原始汇总数据与高清可视化图表**，欢迎直接克隆复现与审阅。

### 目录分类

| 分类 | 项目 | 说明 |
| :--- | :--- | :--- |
| `multi-agent/` | [01-bunny-ifline-v3](./multi-agent/01-bunny-ifline-v3/) | **Space Bunny V3「If 线」6 组硬核实测**：固定 `MiniMax M4 [MAX]` 当编排大脑，替换 6 组不同执行器（含全旗舰 `M4+M4` 基准与 5 组 Flash 小脑），实测 4 道脱敏系统工程题 × 25 项隐藏对抗检查 = 100 分（初始基线 `24/100`，参考解 `100/100`）。 |
| `multi-agent/` | [02-bunny-brains-v4-postmortem](./multi-agent/02-bunny-brains-v4-postmortem/) | **Space Bunny V4 失准复盘（工程 Postmortem）**：固定 `DS-V4.1-Flash [MAX]` 执行器、替换 8 组 `[MAX]` 大脑（32/32 有效完赛、`220.44M` Token、`$30.04 / ¥216.30`）后出现的反直觉失准全解剖，完整公开 4 大根因分析、脱敏数据与高清复现图表。 |
| `multi-agent/` | [03-bunny-opt-v6](./multi-agent/03-bunny-opt-v6/) | **Space Bunny V6 无封顶性能优化效率赛（正篇）**：锁死不思考小脑 `DS-V4.1-Flash [off]` × 8 大海内外旗舰大脑 + 裸跑基线（36/36 全员通过、`740.76M` Token、`$43.99 / ¥316.76`、100% 空载 Apple M5 顺序复测）。`GPT-6.3 Astra [MAX]` 以 `114.21×` 断层第一（`$7.88`），`MiniMax M4 [MAX]` 国产第一（`69.54×` / `$2.33`）并爆冷拿下 O3 C11 NEON 金牌 `343.6×`，8/8 大脑全员稳压裸跑（`49.04×`）。 |

### 致谢

- 真心感谢 **MiniMax 团队** 与 **谢老师（`@Shijie_MiniMax`）** 公开分享 **MiniMax Code / Bunny（非对称模型协同）** 的底层工程思考，直接激发了本次「If 线」对照实验。
- 感谢 **`@JinhuiYuan`** 与 **`@KissKeQing`** 提出的 V4 更换旗舰大脑创意，以及 **`@qoder_ai_ide`** 面向开源贡献者赞助的大力 Token 额度。
