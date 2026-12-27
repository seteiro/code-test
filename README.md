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

> Future coding & multi-agent benchmarks will continue to be archived under top-level categories.

### Acknowledgements

- Huge thanks to the **MiniMax team** and **Shijie (`@Shijie_MiniMax`)** for openly sharing the engineering thinking behind **MiniMax Code / Bunny (Asymmetric Model Coordination)**, which directly inspired this "If-Line" benchmark.

---

## 中文

个人 AI 编程、硬核系统工程与多智能体编排实测归档（代码测试仓库）。

与 [animation-test](https://github.com/seteiro/animation-test)、[hardware-test](https://github.com/seteiro/hardware-test)、[game-test](https://github.com/seteiro/game-test) 同属个人开源实测系列。每个项目均附带**完整脱敏题库、隐藏对抗评分器、100/100 参考解、脱敏原始汇总数据与高清可视化图表**，欢迎直接克隆复现与审阅。

### 目录分类

| 分类 | 项目 | 说明 |
| :--- | :--- | :--- |
| `multi-agent/` | [01-bunny-ifline-v3](./multi-agent/01-bunny-ifline-v3/) | **Space Bunny V3「If 线」6 组硬核实测**：固定 `MiniMax M4 [MAX]` 当编排大脑，替换 6 组不同执行器（含全旗舰 `M4+M4` 基准与 5 组 Flash 小脑），实测 4 道脱敏系统工程题 × 25 项隐藏对抗检查 = 100 分（初始基线 `24/100`，参考解 `100/100`）。 |

### 致谢

- 真心感谢 **MiniMax 团队** 与 **谢老师（`@Shijie_MiniMax`）** 公开分享 **MiniMax Code / Bunny（非对称模型协同）** 的底层工程思考，直接激发了本次「If 线」对照实验。
