#!/usr/bin/env python3
"""
Reproduce all 4 300-DPI charts for Space Bunny V4 Postmortem (8 arms)
directly from ../results/summary_sanitized_v4_8arms.json.
"""
import json
from pathlib import Path
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as mpatches
import numpy as np

plt.rcParams["font.sans-serif"] = ["Hiragino Sans GB", "PingFang SC", "STHeiti", "Arial Unicode MS", "DejaVu Sans"]
plt.rcParams["axes.unicode_minus"] = False
plt.rcParams["text.parse_math"] = False
plt.rcParams["figure.facecolor"] = "#F8FAFC"
plt.rcParams["axes.facecolor"] = "#FFFFFF"
plt.rcParams["savefig.facecolor"] = "#F8FAFC"

BASE_DIR = Path(__file__).resolve().parent.parent
RESULTS_PATH = BASE_DIR / "results" / "summary_sanitized_v4_8arms.json"
OUT_DIR = BASE_DIR / "charts"
USD_TO_RMB = 7.20


def load_summary():
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    return json.loads(RESULTS_PATH.read_text(encoding="utf-8"))


def make_chart1_pareto(summary):
    arms = summary["arms"]
    fig, ax = plt.subplots(figsize=(13.5, 8.2), dpi=300)
    fig.subplots_adjust(left=0.075, right=0.96, top=0.84, bottom=0.14)

    ax.axvspan(0.75, 3.0, color="#EEF2FF", alpha=0.50, zorder=0)
    ax.axvspan(3.8, 11.5, color="#FEF2F2", alpha=0.38, zorder=0)
    ax.text(1.52, 78.55, "高性价比主力带（$0.98 – $2.61 / 国产旗舰 & 自对照）",
            fontsize=9.5, fontweight="bold", color="#3730A3", ha="center", va="bottom",
            bbox=dict(boxstyle="round,pad=0.3", fc="#FFFFFF", ec="#C7D2FE", alpha=0.9))
    ax.text(6.6, 78.55, "海外旗舰高溢价带（$4.67 – $9.07 / 4.8×–9.3× 基准成本）",
            fontsize=9.5, fontweight="bold", color="#991B1B", ha="center", va="bottom",
            bbox=dict(boxstyle="round,pad=0.3", fc="#FFFFFF", ec="#FECACA", alpha=0.9))

    ax.axhline(88, color="#64748B", linestyle="--", linewidth=1.3, alpha=0.75, zorder=1)
    ax.text(10.8, 88.22, "纯小脑自对照红线：88/100（$0.98）— 7 大旗舰大脑均未突破！",
            fontsize=9.2, fontweight="bold", color="#334155", ha="right", va="bottom")

    for a in arms:
        x = a["cost"]["total_usd"]
        y = a["final_total"]
        size = 290 if a["pareto_optimal"] else (240 if a["flagship_pareto_optimal"] else 190)
        edge = "#D97706" if a["pareto_optimal"] else ("#7E22CE" if a["flagship_pareto_optimal"] else "#FFFFFF")
        lw = 2.6 if a["pareto_optimal"] else (2.1 if a["flagship_pareto_optimal"] else 1.6)
        ax.scatter(x, y, s=size, c=a["color"], marker=a["marker"], edgecolors=edge, linewidths=lw, zorder=5)

    annots = {
        "brain0_dsf_self": {
            "xytext": (0.88, 90.05), "ha": "left",
            "text": "★ 全局帕累托唯一最优：DS-V4.1-Flash [MAX] (自对照)\n88/100（+0 审校）| $0.98 / ¥7.03 (1.00×)",
            "fc": "#F1F5F9", "ec": "#D97706", "tc": "#0F172A", "bold": True,
        },
        "brain6_k31pro": {
            "xytext": (2.92, 87.35), "ha": "left",
            "text": "◆ 旗舰第一：Kimi K3.1 Pro [MAX]\n87/100（Q3 并列第一 24）| $2.40 / ¥17.32 (2.46×)",
            "fc": "#FAF5FF", "ec": "#9333EA", "tc": "#3B0764", "bold": True,
        },
        "brain3_neon": {
            "xytext": (4.65, 85.45), "ha": "center",
            "text": "Gemini 4 Neon [MAX]\n86/100（Q4 并列第一 19）\n$6.82 / ¥49.10 (6.98×)",
            "fc": "#EFF6FF", "ec": "#2563EB", "tc": "#1E3A8A", "bold": False,
        },
        "brain4_carbon": {
            "xytext": (8.65, 84.15), "ha": "center",
            "text": "Gemini 4 Carbon [MAX]\n86/100（R1=87→86，-1）\n$9.07 / ¥65.32 (9.29×)",
            "fc": "#F0F9FF", "ec": "#0284C7", "tc": "#0C4A6E", "bold": False,
        },
        "brain8_qwen4max": {
            "xytext": (1.03, 84.65), "ha": "center",
            "text": "◆ 旗舰最省：Qwen4-Max [MAX]\n84/100（全场最快 89.9m）\n$1.61 / ¥11.61 (1.65×)",
            "fc": "#FFF7ED", "ec": "#EA580C", "tc": "#7C2D12", "bold": False,
        },
        "brain2_astra": {
            "xytext": (4.95, 81.45), "ha": "left",
            "text": "GPT-6.3 Astra [MAX]\n83/100（R1=85→83，-2 返工回退）\n$4.67 / ¥33.61 (4.78×)",
            "fc": "#F9FAFB", "ec": "#111827", "tc": "#111827", "bold": False,
        },
        "brain7_glm54": {
            "xytext": (2.78, 82.80), "ha": "left",
            "text": "GLM-5.4 [MAX]\n82/100（R1=83→82，-1）\n$2.61 / ¥18.81 (2.68×)",
            "fc": "#F0FDFA", "ec": "#0D9488", "tc": "#134E4A", "bold": False,
        },
        "brain1_m4": {
            "xytext": (1.50, 79.85), "ha": "right",
            "text": "MiniMax M4 [MAX] (现实线锚点)\n80/100（唯一正审校增益 +1）\n$1.88 / ¥13.50 (1.92×)",
            "fc": "#F0FDF4", "ec": "#16A34A", "tc": "#14532D", "bold": False,
        },
    }

    for a in arms:
        cfg = annots[a["arm_id"]]
        x, y = a["cost"]["total_usd"], a["final_total"]
        ax.annotate(
            cfg["text"], xy=(x, y), xytext=cfg["xytext"], ha=cfg["ha"], va="center",
            fontsize=8.6 if cfg["bold"] else 8.3,
            fontweight="bold" if cfg["bold"] else "medium",
            color=cfg["tc"],
            bbox=dict(boxstyle="round,pad=0.38", facecolor=cfg["fc"], edgecolor=cfg["ec"], linewidth=1.3 if cfg["bold"] else 1.0, alpha=0.96),
            arrowprops=dict(arrowstyle="-|>,head_length=0.45,head_width=0.25", color=cfg["ec"], lw=1.15, shrinkA=4, shrinkB=9, connectionstyle="arc3,rad=0.06"),
            zorder=6,
        )

    ax.set_xscale("log")
    ax.set_xlim(0.75, 11.5)
    ax.set_ylim(78.2, 91.2)
    xticks = [0.8, 1.0, 1.5, 2.0, 3.0, 5.0, 7.0, 10.0]
    ax.set_xticks(xticks)
    ax.set_xticklabels([f"${v:g}\n(¥{v*USD_TO_RMB:.0f})" for v in xticks], fontsize=9.2, color="#334155")
    ax.set_yticks(range(79, 92, 1))
    ax.tick_params(axis="y", labelsize=9.5, colors="#334155")
    ax.grid(True, which="major", linestyle=":", linewidth=0.8, color="#CBD5E1", alpha=0.85)
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)
    ax.spines["left"].set_color("#94A3B8")
    ax.spines["bottom"].set_color("#94A3B8")

    ax.set_xlabel("4 题总账单（美元 USD / 人民币 RMB，对数坐标；按 2026-12 官网标准 API 单价，DeepSeek 系列取非峰时价）", fontsize=10.5, fontweight="bold", color="#1E293B", labelpad=8)
    ax.set_ylabel("100 项隐藏对抗单测总分（基线 20 / 参考解 100）", fontsize=10.5, fontweight="bold", color="#1E293B", labelpad=8)

    handles = [
        plt.Line2D([0], [0], marker="D", color="w", label="纯小脑自对照（DS-V4.1-Flash [MAX]）", markerfacecolor="#475569", markeredgecolor="#D97706", markeredgewidth=2, markersize=9),
        plt.Line2D([0], [0], marker="s", color="w", label="国产旗舰大脑（全 [MAX]）", markerfacecolor="#9333EA", markersize=9),
        plt.Line2D([0], [0], marker="o", color="w", label="现实线锚点（MiniMax M4 [MAX]）", markerfacecolor="#16A34A", markersize=9),
        plt.Line2D([0], [0], marker="^", color="w", label="海外旗舰大脑（全 [MAX]）", markerfacecolor="#2563EB", markersize=9),
    ]
    ax.legend(handles=handles, loc="upper right", frameon=True, facecolor="#FFFFFF", edgecolor="#CBD5E1", fontsize=8.8)

    fig.text(0.075, 0.945, "Space Bunny V4「大脑互换实验」：100 分质量 × 成本帕累托前沿", fontsize=16.5, fontweight="bold", color="#0F172A")
    fig.text(0.075, 0.900, "固定执行器 = DeepSeek-V4.1-Flash [MAX] ｜ 8 组大脑全员实测 [MAX] 最高推理档位 ｜ 4 道硬核系统题 × 25 项隐藏对抗测试 = 100 分（32/32 全有效）",
             fontsize=10.0, color="#475569")
    fig.text(0.075, 0.020, "注：汇率按 1 USD = 7.20 RMB 折算；DS-V4.1-Flash 若按工作日峰时 2× 计费，自对照为 $1.95 / ¥14.07，其余旗舰因执行器部分翻倍账单同步小幅上浮。",
             fontsize=8.5, color="#64748B")

    fig.savefig(OUT_DIR / "chart1_pareto_brains_v4.png", dpi=300)
    plt.close(fig)


def make_chart2_r1_lift(summary):
    arms = summary["arms"]
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(15.5, 7.6), dpi=300, gridspec_kw={"width_ratios": [1.18, 1.0]})
    fig.subplots_adjust(left=0.06, right=0.97, top=0.82, bottom=0.13, wspace=0.28)

    ax1.axhline(0, color="#475569", linestyle="-", linewidth=1.2, alpha=0.8, zorder=1)
    ax1.axvline(85.0, color="#94A3B8", linestyle="--", linewidth=1.1, alpha=0.8, zorder=1)

    ax1.axhspan(0, 1.8, xmin=0.58, xmax=1.0, color="#ECFDF5", alpha=0.45, zorder=0)
    ax1.axhspan(-2.6, 0, xmin=0.58, xmax=1.0, color="#FEF2F2", alpha=0.35, zorder=0)
    ax1.axhspan(0, 1.8, xmin=0.0, xmax=0.58, color="#EFF6FF", alpha=0.35, zorder=0)

    ax1.text(89.5, 1.55, "理想象限：高开局 + 正审校增益\n（本次无一模型落入！）", fontsize=8.8, fontweight="bold", color="#065F46", ha="right", va="top")
    ax1.text(77.7, 1.55, "低开高补象限：开局偏低但审校能救回\n（仅 MiniMax M4 唯一正增益 +1）", fontsize=8.6, fontweight="bold", color="#1E40AF", ha="left", va="top")
    ax1.text(89.5, -2.42, "高开负审象限：高开局但返工反而改坏\n（GPT-6.3 Astra -2、Carbon -1）", fontsize=8.6, fontweight="bold", color="#991B1B", ha="right", va="bottom")

    label_pos = {
        "brain0_dsf_self": (88.20,  0.62, "center", "DS-V4.1-Flash (自对照)\nR1=88 → 88 (Δ=0)"),
        "brain6_k31pro":   (87.90, -0.55, "center", "Kimi K3.1 Pro\nR1=87 → 87 (Δ=0, rw 3/4)"),
        "brain3_neon":     (84.20,  0.62, "right",  "Gemini 4 Neon\nR1=86 → 86 (Q1 +1 / Q4 -1)"),
        "brain4_carbon":   (88.20, -1.58, "center", "Gemini 4 Carbon\nR1=87 → 86 (Δ=-1)"),
        "brain8_qwen4max": (81.80,  0.14, "right",  "Qwen4-Max\nR1=84 → 84 (Δ=0)"),
        "brain2_astra":    (82.60, -2.05, "right",  "GPT-6.3 Astra\nR1=85 → 83 (Δ=-2, 4/4返工)"),
        "brain7_glm54":    (80.60, -1.25, "right",  "GLM-5.4\nR1=83 → 82 (Δ=-1)"),
        "brain1_m4":       (80.15,  1.05, "left",   "MiniMax M4\nR1=79 → 80 (唯一 Δ=+1)"),
    }

    for a in arms:
        px, py = a["r1_total"], a["review_lift_total"]
        ax1.scatter(px, py, s=210, c=a["color"], marker=a["marker"], edgecolors="#FFFFFF", linewidths=1.8, zorder=5)
        tx, ty, ha, txt = label_pos[a["arm_id"]]
        ax1.annotate(
            txt, xy=(px, py), xytext=(tx, ty), ha=ha, va="center",
            fontsize=8.3, fontweight="bold" if a["arm_id"] in ("brain0_dsf_self", "brain1_m4", "brain2_astra", "brain6_k31pro") else "medium",
            color="#0F172A",
            bbox=dict(boxstyle="round,pad=0.28", fc="#FFFFFF", ec=a["color"], lw=1.1, alpha=0.95),
            arrowprops=dict(arrowstyle="-|>,head_length=0.4,head_width=0.22", color=a["color"], lw=1.05, shrinkA=3, shrinkB=8),
            zorder=6,
        )

    ax1.set_xlim(77.3, 89.9)
    ax1.set_ylim(-2.6, 1.75)
    ax1.set_xticks(range(78, 90, 2))
    ax1.set_yticks([-2, -1, 0, 1])
    ax1.set_yticklabels(["-2 分", "-1 分", "0 分", "+1 分"], fontsize=9.2)
    ax1.grid(True, linestyle=":", color="#CBD5E1", alpha=0.8)
    ax1.spines["top"].set_visible(False)
    ax1.spines["right"].set_visible(False)
    ax1.set_xlabel("开局派单力：首轮静默得分 R1（不向模型披露，满分 100）", fontsize=10.0, fontweight="bold", color="#1E293B", labelpad=7)
    ax1.set_ylabel("审校增益力：Δ Review Lift = Final - R1", fontsize=10.0, fontweight="bold", color="#1E293B", labelpad=7)
    ax1.set_title("A. 开局派单力 (R1) × 审校增益力 (Δ) 四象限", fontsize=11.5, fontweight="bold", color="#0F172A", pad=10)

    y_pos = np.arange(len(arms))[::-1]
    for idx, a in enumerate(arms):
        y = y_pos[idx]
        r1, fn, lift = a["r1_total"], a["final_total"], a["review_lift_total"]
        ax2.plot([76, 91.5], [y, y], color="#F1F5F9", lw=10, solid_capstyle="round", zorder=0)
        if lift != 0:
            col_arr = "#16A34A" if lift > 0 else "#DC2626"
            ax2.annotate("", xy=(fn, y), xytext=(r1, y),
                         arrowprops=dict(arrowstyle="-|>,head_length=0.5,head_width=0.3", color=col_arr, lw=2.5), zorder=3)
            ax2.scatter(r1, y, s=95, facecolors="#FFFFFF", edgecolors=a["color"], linewidths=2.0, zorder=4)
            ax2.scatter(fn, y, s=135, facecolors=a["color"], edgecolors="#FFFFFF", linewidths=1.5, zorder=5)
        else:
            ax2.scatter(fn, y, s=135, facecolors=a["color"], edgecolors="#FFFFFF", linewidths=1.5, zorder=5)

        lift_str = f"+{lift}" if lift > 0 else f"{lift}"
        badge_col = "#15803D" if lift > 0 else ("#B91C1C" if lift < 0 else "#475569")
        ax2.text(91.7, y, f"R1 {r1} → {fn}  (Δ {lift_str} | 返工 {a['rework_total']}/4)",
                 va="center", ha="left", fontsize=8.7, fontweight="bold", color=badge_col)

    ax2.set_yticks(y_pos)
    ax2.set_yticklabels([f"#{a['rank']} {a['short']}" for a in arms], fontsize=9.2, fontweight="bold", color="#1E293B")
    ax2.set_xlim(76.0, 102.5)
    ax2.set_xticks([78, 80, 82, 84, 86, 88, 90])
    ax2.grid(True, axis="x", linestyle=":", color="#CBD5E1", alpha=0.8)
    ax2.spines["top"].set_visible(False)
    ax2.spines["right"].set_visible(False)
    ax2.set_xlabel("隐藏对抗单测总分（空心=R1 首轮，实心=Final 终稿）", fontsize=10.0, fontweight="bold", color="#1E293B", labelpad=7)
    ax2.set_title("B. 8 大脑 R1 → Final 轨迹与返工率明细", fontsize=11.5, fontweight="bold", color="#0F172A", pad=10)

    fig.text(0.06, 0.935, "Space Bunny V4 独家拆解：大脑「开局派单力 (R1)」与「审校增益力 (Δ)」四象限", fontsize=15.8, fontweight="bold", color="#0F172A")
    fig.text(0.06, 0.888, "核心反直觉发现：当执行器已是满血 DS-V4.1-Flash [MAX]，全 8 组共触发 23/32 次返工，7 大旗舰大脑总审校净增益竟为 -3 分（仅 MiniMax M4 为正 +1）",
             fontsize=10.0, color="#475569")
    fig.text(0.06, 0.022, "注：每题在 Worker 首轮完工后由内核沙箱在临时快照上静默评分得 R1，再由大脑审校并至多触发 1 轮返工得 Final。",
             fontsize=8.4, color="#64748B")

    fig.savefig(OUT_DIR / "chart2_r1_vs_review_lift_v4.png", dpi=300)
    plt.close(fig)


def make_chart3_scoreboard(summary):
    arms = summary["arms"]
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(15.8, 7.8), dpi=300, gridspec_kw={"width_ratios": [1.22, 1.0]})
    fig.subplots_adjust(left=0.145, right=0.96, top=0.74, bottom=0.11, wspace=0.18)

    n = len(arms)
    col_labels = ["Q1 SSA 编译器\n(25分)", "Q2 B+Tree WAL\n(25分)", "Q3 EBR 跳表\n(25分)", "Q4 Raft 2PC\n(25分)", "总分\n(100分)"]
    mat_norm = np.zeros((n, 5))
    vals = []
    col_max = [max(a["tasks"][c]["final_passed"] for a in arms) for c in range(4)] + [max(a["final_total"] for a in arms)]

    for r, a in enumerate(arms):
        row = []
        for c in range(4):
            sc = a["tasks"][c]["final_passed"]
            r1 = a["tasks"][c]["r1_passed"]
            lift = a["tasks"][c]["review_lift"]
            mat_norm[r, c] = (sc - 14.0) / (25.0 - 14.0)
            row.append((sc, r1, lift))
        mat_norm[r, 4] = (a["final_total"] - 78.0) / (89.0 - 78.0)
        row.append((a["final_total"], a["r1_total"], a["review_lift_total"]))
        vals.append(row)

    cmap = matplotlib.colormaps["YlGnBu"]
    ax1.imshow(np.clip(mat_norm, 0.05, 0.95), cmap=cmap, aspect="auto", vmin=0.0, vmax=1.08)

    for x in np.arange(-0.5, 5, 1):
        ax1.axvline(x, color="#FFFFFF", linewidth=2.2)
    for y in np.arange(-0.5, n, 1):
        ax1.axhline(y, color="#FFFFFF", linewidth=2.2)
    ax1.axvline(3.5, color="#0F172A", linewidth=2.2)

    for r in range(n):
        for c in range(5):
            sc, r1, lift = vals[r][c]
            is_best = (sc == col_max[c])
            dark_bg = mat_norm[r, c] > 0.62
            tc = "#FFFFFF" if dark_bg else "#0F172A"
            star = "★" if is_best else ""
            if c < 4:
                sub = f"({r1}→{sc})" if lift != 0 else ""
                main = f"{star}{sc}/25"
                if sub:
                    ax1.text(c, r - 0.12, main, ha="center", va="center", fontsize=10.2, fontweight="bold" if is_best else "semibold", color=tc)
                    ax1.text(c, r + 0.22, sub, ha="center", va="center", fontsize=7.8, color="#FEF08A" if dark_bg else "#B91C1C", fontweight="bold")
                else:
                    ax1.text(c, r, main, ha="center", va="center", fontsize=10.2, fontweight="bold" if is_best else "semibold", color=tc)
            else:
                ax1.text(c, r, f"{star}{sc}", ha="center", va="center", fontsize=11.5, fontweight="bold", color=tc)

    ax1.set_xticks(range(5))
    ax1.set_xticklabels(col_labels, fontsize=9.2, fontweight="bold", color="#1E293B")
    ax1.xaxis.tick_top()
    ax1.set_yticks(range(n))
    ax1.set_yticklabels([f"#{a['rank']} {a['short']} [MAX]" for a in arms], fontsize=9.3, fontweight="bold", color="#0F172A")
    ax1.tick_params(length=0)
    for sp in ax1.spines.values():
        sp.set_visible(False)
    ax1.set_title("A. 8 组大脑 × 4 道硬核系统题得分热力表（★=该列第一）", fontsize=11.2, fontweight="bold", color="#0F172A", pad=32)

    y_pos = np.arange(n)
    walls = [a["wall_min"] for a in arms]
    colors = [a["color"] for a in arms]
    ax2.barh(y_pos, walls, height=0.60, color=colors, alpha=0.88, edgecolor="#FFFFFF", linewidth=1.2)
    ax2.invert_yaxis()

    for idx, a in enumerate(arms):
        w = a["wall_min"]
        ax2.text(w + 1.8, idx, f"{w:.1f} min  |  返工 {a['rework_total']}/4  |  +{a['total_diff_added']:,} 行",
                 va="center", ha="left", fontsize=8.6, fontweight="bold" if a["arm_id"] in ("brain8_qwen4max", "brain2_astra") else "medium",
                 color="#1E293B")

    ax2.set_yticks(y_pos)
    ax2.set_yticklabels(["" for _ in arms])
    ax2.set_xlim(0, 212)
    ax2.set_xticks([0, 30, 60, 90, 120, 150])
    ax2.set_xticklabels(["0", "30m", "60m", "90m", "120m", "150m"], fontsize=9.2, color="#334155")
    ax2.grid(True, axis="x", linestyle=":", color="#CBD5E1", alpha=0.8)
    ax2.spines["top"].set_visible(False)
    ax2.spines["right"].set_visible(False)
    ax2.set_xlabel("4 题累计墙钟耗时（分钟，含大脑规划/审校 + 执行器编码/压测）", fontsize=9.8, fontweight="bold", color="#1E293B", labelpad=7)
    ax2.set_title("B. 4 题总耗时、返工次数与累计新增代码行数", fontsize=11.2, fontweight="bold", color="#0F172A", pad=32)

    fig.text(0.145, 0.945, "Space Bunny V4 完整成绩单：总分被地板/天花板夹扁，但分题专长分化显著", fontsize=15.5, fontweight="bold", color="#0F172A")
    fig.text(0.145, 0.902, "Q3 并发跳表：Kimi & M4 并列 24/25 ｜ Q4 分布式 Raft 2PC：Gemini 双星 19 分断层领跑 ｜ 最快最精简：Qwen4-Max (89.9m)",
             fontsize=9.5, color="#475569")
    fig.text(0.04, 0.020, "注：每题基线 4–6 分（总基线 20/100），参考解实测 100/100；括号内 (R1→Final) 标注发生分数变化的单题；GPT-6.3 Astra 累计改出 +5,384 行代码（全场最大）却触发两处返工回退。",
             fontsize=8.4, color="#64748B")

    fig.savefig(OUT_DIR / "chart3_scoreboard_time_v4.png", dpi=300)
    plt.close(fig)


def make_chart4_billing(summary):
    arms_cost = sorted(summary["arms"], key=lambda a: a["cost"]["total_usd"])
    n = len(arms_cost)
    y_pos = np.arange(n)

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(16.0, 7.6), dpi=300, gridspec_kw={"width_ratios": [1.15, 1.0]})
    fig.subplots_adjust(left=0.165, right=0.96, top=0.81, bottom=0.14, wspace=0.14)

    w_usd = np.array([a["cost"]["worker_usd"] for a in arms_cost])
    c_usd = np.array([a["cost"]["coord_usd"] for a in arms_cost])

    ax1.barh(y_pos, w_usd, height=0.58, color="#94A3B8", edgecolor="#FFFFFF", linewidth=1.0)
    ax1.barh(y_pos, c_usd, left=w_usd, height=0.58, color=[a["color"] for a in arms_cost], edgecolor="#FFFFFF", linewidth=1.0)

    for idx, a in enumerate(arms_cost):
        tot = a["cost"]["total_usd"]
        rmb = a["cost"]["total_rmb"]
        c_pct = a["cost"]["coord_cost_share_pct"]
        pk_note = ""
        x_end = tot
        if a["arm_id"] == "brain0_dsf_self":
            pk = a["cost"]["total_usd_ds_peak"]
            ax1.scatter(pk, idx, marker="|", s=140, color="#DC2626", linewidths=2.2, zorder=6)
            pk_note = f" (峰时 ${pk:.2f})"
            x_end = pk
        ax1.text(x_end + 0.16, idx, f"${tot:.2f} / ¥{rmb:.2f}  [大脑占 {c_pct:.0f}%]{pk_note}",
                 va="center", ha="left", fontsize=8.4, fontweight="bold" if tot < 1.7 or tot > 6.5 else "medium", color="#0F172A")

    ax1.set_yticks(y_pos)
    ax1.set_yticklabels([f"{a['short']} [MAX] ({a['final_total']}分)" for a in arms_cost], fontsize=9.1, fontweight="bold", color="#0F172A")
    ax1.set_xlim(0, 14.2)
    ax1.set_xticks([0, 2, 4, 6, 8, 10])
    ax1.set_xticklabels([f"${v}\n(¥{v*7.2:.0f})" for v in [0, 2, 4, 6, 8, 10]], fontsize=9.0, color="#334155")
    ax1.grid(True, axis="x", linestyle=":", color="#CBD5E1", alpha=0.8)
    ax1.spines["top"].set_visible(False)
    ax1.spines["right"].set_visible(False)
    ax1.set_xlabel("4 题官网等效 API 账单（USD / RMB，按费用由低到高排序）", fontsize=9.8, fontweight="bold", color="#1E293B", labelpad=7)
    ax1.set_title("A. 官网等效账单拆解（灰=固定执行器，彩色=大脑）", fontsize=11.2, fontweight="bold", color="#0F172A", pad=12)

    leg_handles = [
        mpatches.Patch(facecolor="#94A3B8", label="固定执行器（DS-V4.1-Flash 非峰时）"),
        mpatches.Patch(facecolor="#2563EB", label="编排层大脑（对应各模型官价）"),
        plt.Line2D([0], [0], marker="|", color="#DC2626", linestyle="None", markersize=10, markeredgewidth=2.2, label="DeepSeek 峰时 2× 账单位置"),
    ]
    ax1.legend(handles=leg_handles, loc="lower right", frameon=True, facecolor="#FFFFFF", edgecolor="#CBD5E1", fontsize=8.2)

    w_m = np.array([a["tokens"]["worker_total"] / 1e6 for a in arms_cost])
    c_m = np.array([a["tokens"]["coord_total"] / 1e6 for a in arms_cost])

    ax2.barh(y_pos, w_m, height=0.58, color="#CBD5E1", edgecolor="#FFFFFF", linewidth=1.0)
    ax2.barh(y_pos, c_m, left=w_m, height=0.58, color=[a["color"] for a in arms_cost], edgecolor="#FFFFFF", linewidth=1.0)

    for idx, a in enumerate(arms_cost):
        cm = a["tokens"]["coord_total"] / 1e6
        wm = a["tokens"]["worker_total"] / 1e6
        tm = cm + wm
        ax2.text(tm + 0.6, idx, f"{tm:.1f}M  (脑 {cm:.2f}M + 执 {wm:.1f}M)",
                 va="center", ha="left", fontsize=8.4, fontweight="bold" if a["arm_id"] in ("brain2_astra", "brain8_qwen4max") else "medium",
                 color="#1E293B")

    ax2.set_yticks(y_pos)
    ax2.set_yticklabels(["" for _ in arms_cost])
    ax2.set_xlim(0, 56.0)
    ax2.set_xticks([0, 10, 20, 30, 40])
    ax2.set_xticklabels(["0M", "10M", "20M", "30M", "40M"], fontsize=9.0, color="#334155")
    ax2.grid(True, axis="x", linestyle=":", color="#CBD5E1", alpha=0.8)
    ax2.spines["top"].set_visible(False)
    ax2.spines["right"].set_visible(False)
    ax2.set_xlabel("4 题累计 Token 消耗（百万 Token，含输入/缓存命中/输出）", fontsize=9.8, fontweight="bold", color="#1E293B", labelpad=7)
    ax2.set_title("B. 精确 Token 消耗对比（大脑仅占 2%–8% Token 却占 65%–92% 费用！）", fontsize=11.0, fontweight="bold", color="#0F172A", pad=12)

    tot_all_m = summary["totals_across_8_arms"]["total_tokens_m"]
    tot_all_u = summary["totals_across_8_arms"]["total_usd_offpeak"]
    tot_all_r = summary["totals_across_8_arms"]["total_rmb_offpeak"]
    fig.text(0.165, 0.935, "Space Bunny V4 精确 Token 与官网等效 USD / RMB 账单全景", fontsize=15.8, fontweight="bold", color="#0F172A")
    fig.text(0.165, 0.888, f"8 组有效入榜总计消耗 {tot_all_m:.2f}M Token ｜ 官网非峰时等效总账单 ${tot_all_u:.2f} / ¥{tot_all_r:.2f} ｜ 海外三大脑仅用 2%–5% Token 却吃掉 81%–92% 总账单",
             fontsize=9.6, color="#475569")
    fig.text(0.055, 0.020, "单价口径(USD/1M 输/缓/出)：DS-V4.1-Flash 0.15/0.003/0.60(峰时2×)｜M4 0.80/0.05/3.10｜GLM-5.4 1.40/0.26/4.40｜Qwen4-Max 1.50/0.15/4.50｜K3.1 Pro 2.0/0.2/10｜Neon 3/0.15/15｜Carbon 4/0.2/20｜Astra 8/0.4/40。",
             fontsize=7.8, color="#64748B")

    fig.savefig(OUT_DIR / "chart4_tokens_billing_v4.png", dpi=300)
    plt.close(fig)


if __name__ == "__main__":
    s = load_summary()
    make_chart1_pareto(s)
    make_chart2_r1_lift(s)
    make_chart3_scoreboard(s)
    make_chart4_billing(s)
    print("ALL 4 8-ARM CHARTS UPDATED!")
