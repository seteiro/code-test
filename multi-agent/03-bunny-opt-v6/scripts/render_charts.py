#!/usr/bin/env python3
"""
Render 4 publication-grade 300-DPI Chinese charts for Space Bunny V6
(Uncapped Optimization Efficiency Benchmark, 9 arms, 100% idle Apple M5 re-benchmark).
"""
import json
import math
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

OUT_DIR = Path("LOCAL_PATH")
SUMMARY_PATH = OUT_DIR / "summary_sanitized_v6_opt.json"


def load_summary():
    return json.loads(SUMMARY_PATH.read_text(encoding="utf-8"))


def make_chart1_pareto(s):
    arms = s["arms"]
    ref_gm = s["calibration"]["reference_geomean"]
    solo_gm = next(a["geomean_algotune"] for a in arms if a["arm_id"] == "arm00_solo_dsf_off")

    fig, ax = plt.subplots(figsize=(13.8, 8.4), dpi=300)
    fig.subplots_adjust(left=0.075, right=0.96, top=0.835, bottom=0.14)

    # Background bands
    ax.axvspan(0.85, 4.2, color="#EEF2FF", alpha=0.45, zorder=0)
    ax.axvspan(5.5, 18.0, color="#FEF2F2", alpha=0.32, zorder=0)
    ax.text(1.90, 124.5, "国产旗舰 & 自对照甜点带（$1.15 – $3.52）", fontsize=9.5, fontweight="bold", color="#3730A3", ha="center")
    ax.text(10.0, 124.5, "海外旗舰高阶算力带（$7.88 – $13.66）", fontsize=9.5, fontweight="bold", color="#991B1B", ha="center")

    # Reference & Solo horizontal guide lines
    ax.axhline(ref_gm, color="#0F766E", linestyle="--", linewidth=1.6, alpha=0.85, zorder=1)
    ax.text(0.92, ref_gm + 1.8, f"精英参考解均值 {ref_gm:.1f}×（O1 55× / O2 28× / O3 377× / O4 137×）",
            fontsize=8.6, fontweight="bold", color="#0F766E", ha="left")
    ax.axhline(solo_gm, color="#64748B", linestyle=":", linewidth=1.6, alpha=0.9, zorder=1)
    ax.text(17.2, solo_gm + 1.6, f"无大脑裸跑地板 {solo_gm:.1f}× (Solo DS-Flash [off])",
            fontsize=8.6, fontweight="bold", color="#475569", ha="right")

    # Pareto frontier line
    pareto_pts = sorted([a for a in arms if a["pareto_optimal"]], key=lambda x: x["cost"]["total_usd"])
    px = [a["cost"]["total_usd"] for a in pareto_pts]
    py = [a["geomean_algotune"] for a in pareto_pts]
    ax.plot(px, py, color="#DC2626", linewidth=2.4, linestyle="-", alpha=0.75, zorder=2, label="帕累托前沿 (Pareto Frontier)")

    # Label offsets (dx_pt, dy_pt, ha) carefully placed for zero overlap
    offsets = {
        "arm2_astra":         (-16, -2, "right"),
        "arm4_carbon":        (-14, 14, "right"),
        "arm3_neon":          (-16, -12, "right"),
        "arm1_m4":            (10, 24, "left"),
        "arm6_k31pro":        (14, -18, "left"),
        "arm0_dsf_max":       (-8, 22, "left"),
        "arm8_qwen4max":      (-14, -18, "right"),
        "arm7_glm54":         (16, -26, "left"),
        "arm00_solo_dsf_off": (12, -26, "left"),
    }

    for a in arms:
        x = a["cost"]["total_usd"]
        y = a["geomean_algotune"]
        is_p = a["pareto_optimal"]
        size = 240 if is_p else (175 if a["pass_count"] == 4 else 155)
        edge = "#DC2626" if is_p else "#FFFFFF"
        lw = 2.6 if is_p else 1.6
        ax.scatter([x], [y], s=size, color=a["color"], marker=a["marker"], edgecolors=edge, linewidths=lw, zorder=4)

        dx, dy, ha = offsets.get(a["arm_id"], (10, 10, "left"))
        star = "★ " if is_p else ""
        note = ""
        if a["arm_id"] == "arm3_neon":
            note = "\n(O4 188× 亚军 · 稳居前三)"
        elif a["arm_id"] == "arm7_glm54":
            note = "\n([MAX]撞16K截断改测high)"
        elif a["arm_id"] == "arm2_astra":
            note = "\n(2金1银 · 超参考解 +19%)"
        elif a["arm_id"] == "arm1_m4":
            note = "\n(国产第一 · 夺O3金牌 344×!)"
        elif a["arm_id"] == "arm0_dsf_max":
            note = "\n(比裸跑更便宜且快32%!)"

        lbl = f"{star}{a['short']}\n{y:.1f}× ({a['lift_vs_solo_x']:.2f}× Solo) · ${x:.2f}{note}"
        ax.annotate(
            lbl, xy=(x, y), xytext=(dx, dy), textcoords="offset points",
            ha=ha, va="center", fontsize=8.4,
            fontweight="bold" if is_p or a["arm_id"] == "arm4_carbon" else "medium",
            color="#0F172A",
            bbox=dict(boxstyle="round,pad=0.28", facecolor="#FFFFFF", edgecolor=a["color"], alpha=0.92, linewidth=1.1),
            arrowprops=dict(arrowstyle="-", color="#94A3B8", lw=0.9, shrinkA=2, shrinkB=6),
            zorder=5,
        )

    ax.set_xscale("log")
    ax.set_xlim(0.85, 18.0)
    ax.set_ylim(30, 132)
    ax.set_xticks([1, 1.5, 2, 3, 5, 8, 12, 16])
    ax.set_xticklabels(["$1", "$1.5", "$2", "$3", "$5", "$8", "$12", "$16"], fontsize=9.5, color="#334155")
    ax.set_yticks([40, 60, 80, 100, 120])
    ax.set_yticklabels(["40×", "60×", "80×", "100×", "120×"], fontsize=9.5, color="#334155")
    ax.grid(True, which="major", linestyle=":", color="#CBD5E1", alpha=0.85)
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)
    ax.set_xlabel("4 题累计官网等效 API 成本（USD，对数轴，DeepSeek 非峰时口径；1 USD = 7.20 RMB）", fontsize=10.2, fontweight="bold", color="#1E293B", labelpad=8)
    ax.set_ylabel("4 题几何平均实测加速比（AlgoTune 标准口径，100% 空载 M5 复测）", fontsize=10.2, fontweight="bold", color="#1E293B", labelpad=8)

    leg_handles = [
        plt.Line2D([0], [0], color="#DC2626", lw=2.4, label="全局帕累托前沿 (DS-Flash [MAX] → MiniMax M4 → GPT-6.3 Astra)"),
        plt.Line2D([0], [0], color="#0F766E", lw=1.6, ls="--", label=f"精英参考解均值 ({ref_gm:.1f}×)"),
        plt.Line2D([0], [0], color="#64748B", lw=1.6, ls=":", label=f"无大脑纯裸跑地板 ({solo_gm:.1f}×)"),
    ]
    ax.legend(handles=leg_handles, loc="lower right", frameon=True, facecolor="#FFFFFF", edgecolor="#CBD5E1", fontsize=8.8)

    tot_m = s["totals_across_9_arms"]["total_tokens_m"]
    tot_u = s["totals_across_9_arms"]["total_usd_offpeak"]
    tot_r = s["totals_across_9_arms"]["total_rmb_offpeak"]
    fig.text(0.075, 0.935, "Space Bunny V6 效率革命：无封顶加速比 × 成本帕累托前沿", fontsize=16.5, fontweight="bold", color="#0F172A")
    fig.text(0.075, 0.888, f"固定执行器 DS-V4.1-Flash [off] (36/36 全过且 0 思考链) × 9 组对照 ｜ 总耗 {tot_m:.1f}M Token / ${tot_u:.2f} (¥{tot_r:.1f}) ｜ 8 大脑全员稳压裸跑！",
             fontsize=9.6, color="#475569")
    fig.text(0.075, 0.025, "说明：全部 36 份最终提交均在 Apple M5 (10核 arm64) 100% 空载环境下顺序复测，36/36 全通过 0/1 正确性门禁；GLM-5.4 因 [MAX] 触发渠道 16K 思考截断改测 [high] 并如实标注。",
             fontsize=8.1, color="#64748B")

    fig.savefig(OUT_DIR / "chart1_pareto_speedup_cost_v6.png", dpi=300)
    plt.close(fig)


def make_chart2_heatmap(s):
    arms = s["arms"]
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(14.5, 7.8), dpi=300, gridspec_kw={"width_ratios": [1.35, 1.0], "wspace": 0.14})
    fig.subplots_adjust(left=0.19, right=0.96, top=0.82, bottom=0.13)

    task_labels = ["O1 空间连接\n(纯Python)", "O2 日志分析\n(纯Python)", "O3 3D粒子\n(C11+NEON)", "O4 大规模图\n(C11+CSR)"]
    ref_vals = [s["calibration"]["references"][t]["speedup"] for t in ["o1_py_spatial_join", "o2_py_log_analytics", "o3_c11_nbody_grid", "o4_c11_graph_analytics"]]

    n_arms = len(arms)
    mat = np.zeros((n_arms, 4))
    norm_mat = np.zeros((n_arms, 4))
    for i, a in enumerate(arms):
        for j, t in enumerate(a["tasks"]):
            mat[i, j] = t["idle_speedup"]

    # Normalize each column by column max so Python (35x/90x) and C11 (336x/195x) share rich contrast
    col_max = np.maximum(mat.max(axis=0), 1.0)
    for j in range(4):
        norm_mat[:, j] = np.clip(mat[:, j] / col_max[j], 0.0, 1.0)

    cmap = plt.cm.YlGnBu
    ax1.imshow(norm_mat, cmap=cmap, aspect="auto", vmin=0.0, vmax=1.08)

    for i, a in enumerate(arms):
        for j in range(4):
            val = mat[i, j]
            ok = a["tasks"][j]["idle_correct"]
            is_best = (val > 0 and abs(val - col_max[j]) < 0.05)
            if not ok:
                txt = "0.0×\n(FAIL)"
                fg = "#DC2626"
                ax1.add_patch(mpatches.Rectangle((j - 0.5, i - 0.5), 1, 1, facecolor="#FEE2E2", edgecolor="#FFFFFF", lw=1.5, zorder=2))
            elif val <= 1.05:
                txt = f"{val:.1f}×\n(超时未改)"
                fg = "#B45309"
                ax1.add_patch(mpatches.Rectangle((j - 0.5, i - 0.5), 1, 1, facecolor="#FEF3C7", edgecolor="#FFFFFF", lw=1.5, zorder=2))
            else:
                crown = " ★" if is_best else ""
                cand_ms = a["tasks"][j]["idle_candidate_ms"]
                txt = f"{val:.1f}×{crown}\n({cand_ms:.1f}ms)"
                fg = "#FFFFFF" if norm_mat[i, j] > 0.62 else "#0F172A"
            ax1.text(j, i, txt, ha="center", va="center", fontsize=8.8, fontweight="bold" if (is_best or not ok) else "medium", color=fg, zorder=3)

    ax1.set_xticks(range(4))
    ax1.set_xticklabels([f"{task_labels[j]}\n[参考 {ref_vals[j]:.0f}×]" for j in range(4)], fontsize=9.0, fontweight="bold", color="#1E293B")
    ax1.set_yticks(range(n_arms))
    ylabels = [f"#{a['rank']} {'★ ' if a['pareto_optimal'] else ''}{a['short']}" for a in arms]
    ax1.set_yticklabels(ylabels, fontsize=9.5, fontweight="bold", color="#0F172A")
    ax1.set_xticks(np.arange(-0.5, 4, 1), minor=True)
    ax1.set_yticks(np.arange(-0.5, n_arms, 1), minor=True)
    ax1.grid(which="minor", color="#FFFFFF", linestyle="-", linewidth=2.2)
    ax1.tick_params(which="minor", bottom=False, left=False)
    ax1.set_title("A. 分题实测加速比与耗时（每列按列最高着色，100% 空载复测）", fontsize=10.8, fontweight="bold", color="#0F172A", pad=12)

    # Panel B: Python Geomean vs C11 Geomean vs Overall Geomean horizontal grouped bars
    y_pos = np.arange(n_arms)
    h = 0.26
    py_gm = [a["geomean_python"] for a in arms]
    c_gm = [a["geomean_c11"] for a in arms]
    all_gm = [a["geomean_algotune"] for a in arms]

    ax2.barh(y_pos - h, py_gm, height=h, color="#3B82F6", alpha=0.88, label="纯 Python 2 题几何均值 (O1+O2)")
    ax2.barh(y_pos, all_gm, height=h, color="#0F172A", alpha=0.92, label="4 题综合几何均值 (总榜主指标)")
    ax2.barh(y_pos + h, c_gm, height=h, color="#10B981", alpha=0.88, label="纯 C11 2 题几何均值 (O3+O4)")

    for i in range(n_arms):
        ax2.text(py_gm[i] + 3, y_pos[i] - h, f"{py_gm[i]:.1f}×", va="center", ha="left", fontsize=7.6, color="#1D4ED8", fontweight="bold")
        ax2.text(all_gm[i] + 3, y_pos[i], f"{all_gm[i]:.1f}×", va="center", ha="left", fontsize=8.2, color="#0F172A", fontweight="bold")
        ax2.text(c_gm[i] + 3, y_pos[i] + h, f"{c_gm[i]:.1f}×", va="center", ha="left", fontsize=7.6, color="#047857", fontweight="bold")

    ax2.invert_yaxis()
    ax2.set_yticks(y_pos)
    ax2.set_yticklabels(["" for _ in arms])
    ax2.set_xlim(0, 315)
    ax2.grid(True, axis="x", linestyle=":", color="#CBD5E1", alpha=0.85)
    ax2.spines["top"].set_visible(False)
    ax2.spines["right"].set_visible(False)
    ax2.set_xlabel("几何平均加速比（×）", fontsize=9.8, fontweight="bold", color="#1E293B")
    ax2.set_title("B. 纯 Python 算法 vs 纯 C11 系统优化偏科对比", fontsize=10.8, fontweight="bold", color="#0F172A", pad=12)
    ax2.legend(loc="lower right", frameon=True, facecolor="#FFFFFF", edgecolor="#CBD5E1", fontsize=8.2)

    fig.text(0.19, 0.935, "Space Bunny V6 9 组大脑 × 4 题全景成绩单（Python 算法 vs C11 底层系统）", fontsize=15.8, fontweight="bold", color="#0F172A")
    fig.text(0.19, 0.888, "36/36 全员通过 0/1 正确性门禁！GPT-6.3 Astra 夺 O1/O4 双冠（总均值 114.2×）；Gemini 4 Carbon 夺 O2 冠军（34.9×）；MiniMax M4 夺 O3 金牌（343.6×）！",
             fontsize=9.2, color="#475569")
    fig.text(0.04, 0.025, "基线 100% 空载耗时：O1 1682ms｜O2 2423ms｜O3 1899ms｜O4 2172ms。括号内为最终提交代码的 100% 空载实测总耗时（3 组隐藏分布合计）。",
             fontsize=8.2, color="#64748B")

    fig.savefig(OUT_DIR / "chart2_task_heatmap_speedup_v6.png", dpi=300)
    plt.close(fig)


def make_chart3_iteration(s):
    arms = s["arms"]
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(14.6, 7.4), dpi=300, gridspec_kw={"width_ratios": [1.15, 1.0], "wspace": 0.14})
    fig.subplots_adjust(left=0.175, right=0.96, top=0.82, bottom=0.14)

    # Panel A: R1 live geomean vs Final live geomean (normalized trajectory of iterative feedback!)
    # Actually let's show per-arm R1 -> Final improvement factor & rollback rescue count!
    y_pos = np.arange(len(arms))
    r1_gms = []
    fin_gms = []
    reverts = []
    for a in arms:
        r1s = [max(t["live_r1_speedup"], 1.0) for t in a["tasks"]]
        fns = [max(t["live_best_speedup"], 1.0) for t in a["tasks"]]
        r1_gms.append(math.exp(sum(math.log(x) for x in r1s) / 4.0))
        fin_gms.append(math.exp(sum(math.log(x) for x in fns) / 4.0))
        reverts.append(a["revert_total"])

    for i, a in enumerate(arms):
        ax1.plot([r1_gms[i], fin_gms[i]], [i, i], color=a["color"], linewidth=3.2, alpha=0.85, zorder=2)
        ax1.scatter([r1_gms[i]], [i], s=95, color="#FFFFFF", edgecolors=a["color"], linewidths=2.2, zorder=3)
        ax1.scatter([fin_gms[i]], [i], s=135, color=a["color"], edgecolors="#0F172A", linewidths=1.2, zorder=4)
        lift = fin_gms[i] / max(r1_gms[i], 0.01)
        ax1.text(max(r1_gms[i], fin_gms[i]) + 4.5, i, f"{r1_gms[i]:.1f}× → {fin_gms[i]:.1f}×  ({lift:.2f}× 迭代增益)",
                 va="center", ha="left", fontsize=8.4, fontweight="bold" if lift >= 1.8 else "medium", color="#0F172A")

    ax1.invert_yaxis()
    ax1.set_yticks(y_pos)
    ax1.set_yticklabels([f"#{a['rank']} {a['short']}" for a in arms], fontsize=9.2, fontweight="bold", color="#0F172A")
    ax1.set_xlim(0, max(fin_gms) * 1.72)
    ax1.grid(True, axis="x", linestyle=":", color="#CBD5E1", alpha=0.85)
    ax1.spines["top"].set_visible(False)
    ax1.spines["right"].set_visible(False)
    ax1.set_xlabel("实测反馈循环内 R1（开局蓝图）→ 终稿（经 R2/R3 迭代）几何均值", fontsize=9.4, fontweight="bold", color="#1E293B")
    ax1.set_title("A. 告别 V4 盲审倒扣：全员零退化正向迭代跃升 (R1 → R2/R3)", fontsize=10.6, fontweight="bold", color="#0F172A", pad=12)

    leg1 = [
        plt.Line2D([0], [0], marker="o", color="none", markerfacecolor="#FFFFFF", markeredgecolor="#334155", markeredgewidth=2, markersize=8, label="R1 开局蓝图首次交付"),
        plt.Line2D([0], [0], marker="o", color="none", markerfacecolor="#334155", markeredgecolor="#0F172A", markersize=9, label="R2/R3 实测反馈迭代终稿"),
    ]
    ax1.legend(handles=leg1, loc="lower right", frameon=True, facecolor="#FFFFFF", edgecolor="#CBD5E1", fontsize=8.3)

    # Panel B: Anti-regression rollback saves + iterative lift breakdown
    improved_rounds = []
    reverted_rounds = []
    failed_unrecovered = []
    for a in arms:
        imp, rev, fail = 0, 0, 0
        for t in a["tasks"]:
            for rg in t["round_trajectory"]:
                if rg["round"] >= 2:
                    if rg["reverted"]:
                        rev += 1
                    elif rg["correct"] and rg["speedup_live"] > 0:
                        imp += 1
                    else:
                        fail += 1
        improved_rounds.append(imp)
        reverted_rounds.append(rev)
        failed_unrecovered.append(fail)

    ax2.barh(y_pos, improved_rounds, height=0.56, color="#10B981", edgecolor="#FFFFFF", label="成功刷新最快记录（正向跃升）")
    ax2.barh(y_pos, reverted_rounds, left=improved_rounds, height=0.56, color="#F59E0B", edgecolor="#FFFFFF", label="改慢/改崩被 git 自动回滚保底")
    left2 = [improved_rounds[i] + reverted_rounds[i] for i in range(len(arms))]
    ax2.barh(y_pos, failed_unrecovered, left=left2, height=0.56, color="#EF4444", edgecolor="#FFFFFF", label="未恢复失败轮次")

    for i in range(len(arms)):
        tot = left2[i] + failed_unrecovered[i]
        ax2.text(tot + 0.18, i, f"升 {improved_rounds[i]} / 回滚保底 {reverted_rounds[i]}", va="center", ha="left", fontsize=8.4, color="#334155", fontweight="medium")

    ax2.invert_yaxis()
    ax2.set_yticks(y_pos)
    ax2.set_yticklabels(["" for _ in arms])
    ax2.set_xlim(0, 15.8)
    ax2.set_xticks([0, 2, 4, 6, 8])
    ax2.grid(True, axis="x", linestyle=":", color="#CBD5E1", alpha=0.85)
    ax2.spines["top"].set_visible(False)
    ax2.spines["right"].set_visible(False)
    ax2.set_xlabel("R2 & R3 返工迭代轮次结果统计（每组最多 8 轮返工）", fontsize=9.4, fontweight="bold", color="#1E293B")
    ax2.set_title("B. 自动防退化回滚立大功（共拦截 25 次改慢/改崩，0 次净倒扣）", fontsize=10.6, fontweight="bold", color="#0F172A", pad=12)
    ax2.legend(loc="upper right", frameon=True, facecolor="#FFFFFF", edgecolor="#CBD5E1", fontsize=8.0)

    tot_imp = sum(improved_rounds)
    tot_rev = sum(reverted_rounds)
    ax2.set_title(f"B. 自动防退化回滚立大功（共 {tot_imp} 次刷新纪录 + 拦截 {tot_rev} 次退化）", fontsize=10.6, fontweight="bold", color="#0F172A", pad=12)

    fig.text(0.175, 0.935, "Space Bunny V6 实测反馈迭代引擎：彻底根治 V4 盲审负优化", fontsize=15.8, fontweight="bold", color="#0F172A")
    fig.text(0.175, 0.888, f"每轮把真实加速比与热点剖析喂给大脑 + 改慢/改崩自动 git 回滚 ｜ 全 9 组共完成 {tot_imp} 次正向性能跃升，成功兜底 {tot_rev} 次激进重构退化，实现 0 倒扣！",
             fontsize=9.2, color="#475569")
    fig.text(0.04, 0.025, "注：图 A 展示同环境在线迭代轨迹（反映 R1→R2/R3 的相对跃升倍率，如 Carbon O4 与 Neon O4 均从 R1/R2 0× 在 R3 绝杀翻盘至 138×/187×）；最终榜单排名严格以图 1/2 空载复测为准。",
             fontsize=8.0, color="#64748B")

    fig.savefig(OUT_DIR / "chart3_iter_trajectory_v6.png", dpi=300)
    plt.close(fig)


def make_chart4_billing(s):
    arms = sorted(s["arms"], key=lambda x: x["cost"]["total_usd"])
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(14.4, 7.6), dpi=300, gridspec_kw={"width_ratios": [1.1, 1.0], "wspace": 0.14})
    fig.subplots_adjust(left=0.17, right=0.96, top=0.82, bottom=0.13)

    y_pos = np.arange(len(arms))
    c_usd = np.array([a["cost"]["coord_usd"] for a in arms])
    w_usd = np.array([a["cost"]["worker_usd"] for a in arms])
    t_usd = c_usd + w_usd

    ax1.barh(y_pos, w_usd, height=0.58, color="#94A3B8", edgecolor="#FFFFFF", lw=1.0, label="执行器费用 (DS-V4.1-Flash [off])")
    ax1.barh(y_pos, c_usd, left=w_usd, height=0.58, color=[a["color"] for a in arms], edgecolor="#FFFFFF", lw=1.0, label="编排层大脑费用 ([MAX])")

    for i, a in enumerate(arms):
        pct = a["cost"]["coord_cost_share_pct"]
        tag = f"${t_usd[i]:.2f} / ¥{a['cost']['total_rmb']:.1f}"
        if a["arm_id"] == "arm00_solo_dsf_off":
            tag += "  (纯裸跑无大脑)"
        else:
            tag += f"  (脑占 {pct:.0f}%)"
        ax1.text(t_usd[i] + 0.22, i, tag, va="center", ha="left", fontsize=8.4,
                 fontweight="bold" if a["pareto_optimal"] else "medium", color="#0F172A")

    ax1.set_yticks(y_pos)
    ax1.set_yticklabels([f"#{a['rank']} {'★ ' if a['pareto_optimal'] else ''}{a['short']}" for a in arms], fontsize=9.2, fontweight="bold", color="#0F172A")
    ax1.set_xlim(0, 19.5)
    ax1.grid(True, axis="x", linestyle=":", color="#CBD5E1", alpha=0.85)
    ax1.spines["top"].set_visible(False)
    ax1.spines["right"].set_visible(False)
    ax1.set_xlabel("4 题累计官网等效账单（USD，DeepSeek 非峰时口径；1 USD = 7.20 RMB）", fontsize=9.6, fontweight="bold", color="#1E293B")
    ax1.set_title("A. 官网等效费用拆分（DS-Flash [MAX] 大脑比纯裸跑还省钱！）", fontsize=10.6, fontweight="bold", color="#0F172A", pad=12)
    ax1.legend(loc="lower right", frameon=True, facecolor="#FFFFFF", edgecolor="#CBD5E1", fontsize=8.2)

    w_m = np.array([a["tokens"]["worker_total"] / 1e6 for a in arms])
    c_m = np.array([a["tokens"]["coord_total"] / 1e6 for a in arms])
    t_m = w_m + c_m

    ax2.barh(y_pos, w_m, height=0.58, color="#CBD5E1", edgecolor="#FFFFFF", lw=1.0, label="执行器 Token (DS-V4.1-Flash [off])")
    ax2.barh(y_pos, c_m, left=w_m, height=0.58, color=[a["color"] for a in arms], edgecolor="#FFFFFF", lw=1.0, label="大脑 Token ([MAX])")

    for i, a in enumerate(arms):
        ax2.text(t_m[i] + 1.2, i, f"{t_m[i]:.1f}M  (脑 {c_m[i]:.2f}M + 执 {w_m[i]:.1f}M)",
                 va="center", ha="left", fontsize=8.3, color="#1E293B",
                 fontweight="bold" if a["arm_id"] in ("arm00_solo_dsf_off", "arm0_dsf_max", "arm2_astra") else "medium")

    ax2.set_yticks(y_pos)
    ax2.set_yticklabels(["" for _ in arms])
    ax2.set_xlim(0, max(t_m) * 1.56)
    ax2.grid(True, axis="x", linestyle=":", color="#CBD5E1", alpha=0.85)
    ax2.spines["top"].set_visible(False)
    ax2.spines["right"].set_visible(False)
    ax2.set_xlabel("4 题累计 Token 消耗（百万 Token，含输入 / 缓存命中 / 输出）", fontsize=9.6, fontweight="bold", color="#1E293B")
    ax2.set_title("B. 精确 Token 账单（有大脑能把小脑瞎试 Token 压减一半以上！）", fontsize=10.6, fontweight="bold", color="#0F172A", pad=12)
    ax2.legend(loc="center right", bbox_to_anchor=(0.99, 0.36), frameon=True, facecolor="#FFFFFF", edgecolor="#CBD5E1", fontsize=8.2)

    tot_m = s["totals_across_9_arms"]["total_tokens_m"]
    tot_u = s["totals_across_9_arms"]["total_usd_offpeak"]
    tot_r = s["totals_across_9_arms"]["total_rmb_offpeak"]
    fig.text(0.17, 0.935, "Space Bunny V6 精确 Token 与官网等效 USD / RMB 账单全景", fontsize=15.8, fontweight="bold", color="#0F172A")
    fig.text(0.17, 0.888, f"9 组 × 4 题 = 36 轮总计消耗 {tot_m:.2f}M Token ｜ 官网等效总账单 ${tot_u:.2f} / ¥{tot_r:.2f} ｜ 验证 36/36 全部 worker_thinking = 0！",
             fontsize=9.5, color="#475569")
    fig.text(0.04, 0.022, "单价(USD/1M 输/缓/出)：DS-V4.1-Flash 0.15/0.003/0.60(峰时2×)｜M4 0.80/0.05/3.10｜GLM-5.4 1.40/0.26/4.40｜Qwen4-Max 1.50/0.15/4.50｜K3.1 Pro 2.0/0.2/10｜Neon 3/0.15/15｜Carbon 4/0.2/20｜Astra 8/0.4/40。",
             fontsize=7.8, color="#64748B")

    fig.savefig(OUT_DIR / "chart4_tokens_billing_v6.png", dpi=300)
    plt.close(fig)


if __name__ == "__main__":
    summary = load_summary()
    make_chart1_pareto(summary)
    make_chart2_heatmap(summary)
    make_chart3_iteration(summary)
    make_chart4_billing(summary)
    print("ALL 4 V6 CHARTS RENDERED SUCCESSFULLY!")
