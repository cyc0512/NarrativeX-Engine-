#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""v7 日常链修正 2 项：
1) 进门/门禁段被切片挤掉（18:00 直接落到 goodnight 切片，进门台词永远不播）：
   - rt_home_arrive 补 18:00–19:30 窗口（1080–1170），删掉重复的 rt_home_goodnight
   - rt_company_gate 补 08:00–11:30 窗口（480–690）
2) 切片选择确定化：多窗口重叠时取 slice_from 最小者（最早的一段），
   平手按节点 id 排，避免 unordered_map 遍历顺序导致起演点抖动。
"""
import json
import re
from pathlib import Path

# ---- 1. 数据 ----
P = Path("data/story_v1_home.json")
d = json.loads(P.read_text(encoding="utf-8"))
ns = d["nodes"]

ns.pop("rt_home_goodnight", None)

ns["rt_home_arrive"]["slice_from"] = 1080
ns["rt_home_arrive"]["slice_to"] = 1170
ns["rt_company_gate"]["slice_from"] = 480
ns["rt_company_gate"]["slice_to"] = 690

P.write_text(json.dumps(d, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
print("数据修正完成：删 goodnight，arrive 1080-1170，gate 480-690")

# ---- 2. 选择逻辑 ----
C = Path("src/EngineAdapter.cpp")
s = C.read_text(encoding="utf-8")

old_collect = """    const nx::NodeSpec* entry = nullptr;
    std::vector<const nx::NodeSpec*> slices;
    for (const auto& kv : catalog_->nodes) {
        const nx::NodeSpec& n = kv.second;
        if (!n.routine || n.routine_id != locationId) continue;
        if (n.routine_role == "entry") entry = &n;
        if (n.routine_role == "slice") slices.push_back(&n);
    }"""
new_collect = """    const nx::NodeSpec* entry = nullptr;
    std::vector<const nx::NodeSpec*> slices;
    for (const auto& kv : catalog_->nodes) {
        const nx::NodeSpec& n = kv.second;
        if (!n.routine || n.routine_id != locationId) continue;
        if (n.routine_role == "entry") entry = &n;
        // 带窗口的节点（含 entry，如 18:00 进门段）都参与起演选择。
        if (n.slice_from >= 0) slices.push_back(&n);
    }"""
assert s.count(old_collect) == 1, f"collect anchor={s.count(old_collect)}"
s = s.replace(old_collect, new_collect, 1)

old_pick = """    const int clock = clockMinuteOfDayLocked();
    const nx::NodeSpec* start = entry;
    for (const nx::NodeSpec* s : slices) {
        if (s->slice_from < 0) continue;
        const bool hit = (s->slice_from <= s->slice_to)
            ? (clock >= s->slice_from && clock < s->slice_to)
            : (clock >= s->slice_from || clock < s->slice_to);  // 跨零点窗口
        if (hit) { start = s; break; }
    }"""
new_pick = """    const int clock = clockMinuteOfDayLocked();
    const nx::NodeSpec* start = entry;
    int bestFrom = -1;
    for (const nx::NodeSpec* s : slices) {
        const bool hit = (s->slice_from <= s->slice_to)
            ? (clock >= s->slice_from && clock < s->slice_to)
            : (clock >= s->slice_from || clock < s->slice_to);  // 跨零点窗口
        if (!hit) continue;
        // 多窗口重叠（如 08:00-11:30 门禁 与 09:00-11:30 早会）取最早一段先演，
        // 后面的由 next 链自然接上；平手按 id 排，保证不受遍历顺序影响。
        if (bestFrom < 0 || s->slice_from < bestFrom ||
            (s->slice_from == bestFrom && start && s->id < start->id)) {
            bestFrom = s->slice_from;
            start = s;
        }
    }"""
assert s.count(old_pick) == 1, f"pick anchor={s.count(old_pick)}"
s = s.replace(old_pick, new_pick, 1)

C.write_text(s, encoding="utf-8")
print("tryStartRoutine 选择逻辑已确定化")
