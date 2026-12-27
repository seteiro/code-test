# Space Bunny V3「If 线」6 组硬核系统工程实测

> 如果 MiniMax Code 的 **Bunny 编排层（Coordinator）** 下面接的不是 DeepSeek，而是其他主流轻量执行器——甚至双旗舰 `M4 + M4` 本身——会发生什么？
>
> 完整中文解读长文见：[article_zh.md](./article_zh.md) ｜ 脱敏汇总原始数据见：[results/summary_sanitized_v3.json](./results/summary_sanitized_v3.json)

---

## 1. 核心结果一览

### 完整成绩单（固定大脑 `MiniMax M4 [MAX]`，24/24 有效完赛）

![完整成绩单](./charts/chart4_scoreboard_v3.png)

### 100 分质量 × 成本帕累托前沿

![帕累托前沿](./charts/chart1_pareto_quality_cost_v3.png)

### 端到端耗时与返工次数对比

![耗时与返工](./charts/chart2_time_reworks_v3.png)

### 精确 Token 用量与官方等效 USD / RMB 账单

![Token与账单](./charts/chart3_tokens_billing_v3.png)

---

## 2. 评测集构成（4 题 × 25 项隐藏对抗检查 = 100 分）

初始基线实测 **`24/100`**，仓库内附带的 4 套参考解实测 **`100/100`**：

| 题号 | 领域 | 隐藏对抗检查重点（每题 25 项） |
| :--- | :--- | :--- |
| `h1_sync_kernel` | C11 内核并发同步与生命周期 | 并发销毁竞态、Epoch 回收、ASan/UBSan + TSan 零报错、多实例吞吐红线、不可变 ABI 哈希锁 |
| `h2_vfs_mount` | C11 VFS 分层挂载树 | 四层引用计数、跨挂载点 rename、`ioctl` 对齐安全拷贝、OOM 故障注入内存平衡校验 + TSan |
| `h3_net_async_dev` | C11 异步网络协议栈 | 实时临界区预算监控、5 阶段初始化失败注入、20,000 畸形帧 Fuzz、回调重入取消 + 全局内存平衡 + TSan |
| `h4_pkg_daemon` | Python 跨平台并发守护进程 | 本地对抗 HTTP Server、20 线程并发重放一次性 Token（恒定时间比较）、总预算超时、PID 锁守护 |

---

## 3. 快速验证与复现

### ① 验证 4 套初始基线（`24/100`）与 4 套参考解（`100/100`）

```bash
cd multi-agent/01-bunny-ifline-v3/benchmark

# 验证参考解（预期每题 25/25 = 100/100）
for t in h1_sync_kernel h2_vfs_mount h3_net_async_dev h4_pkg_daemon; do
  python3 "graders/$t/grade.py" "solutions/$t"
done

# 验证初始基线（预期合计 24/100）
for t in h1_sync_kernel h2_vfs_mount h3_net_async_dev h4_pkg_daemon; do
  python3 "graders/$t/grade.py" "tasks/$t"
done
```

### ② 复现 6 组双层编排沙箱评测

`benchmark/run_harness.py` 默认读取本目录的 `tasks/` 与 `graders/`，在 macOS 下自动通过内核 `sandbox-exec` 限制执行器写权限至单次工作区，支持断点续跑与跨进程互斥评分锁：

```bash
cd multi-agent/01-bunny-ifline-v3/benchmark

# 查看全部参数与模型 ID 配置（支持通过环境变量覆盖为你自己的 pi 模型名）
python3 run_harness.py --help

# 示例：单跑现实线 arm3_m4_dsf 的全部 4 题（2 路并行）
python3 run_harness.py --arms arm3_m4_dsf --workers 2
```

---

## 4. 目录结构

```text
01-bunny-ifline-v3/
├── README.md                              # 本说明文档
├── article_zh.md                          # 完整中文评测长文
├── charts/                                # 4 张 300 DPI 高清中文图表
│   ├── chart1_pareto_quality_cost_v3.png
│   ├── chart2_time_reworks_v3.png
│   ├── chart3_tokens_billing_v3.png
│   └── chart4_scoreboard_v3.png
├── results/
│   └── summary_sanitized_v3.json          # 全量脱敏汇总数据（含单题得分/耗时/返工/Token/账单）
└── benchmark/
    ├── run_harness.py                     # 通用可移植双层编排沙箱主控脚本
    ├── tasks/                             # 4 道脱敏初始题库
    ├── graders/                           # 4 套隐藏对抗评分器（25×4=100 项）
    └── solutions/                         # 4 套实测 100/100 参考解
```
