#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""v7 日常链：work_busy 随机判定（按天一次，全链统一）

用户裁定（1202 晚）：工作量随机判。
- 粒度：**每天进公司时抽一次**，整条公司日常链共用结果（不会早会忙、午餐闲）。
- 稳定性：种子 = playerName|day|company（与 sampleWorldNpcs 同一套 std::hash 写法），
  同一天重进/读档结果不变，避免刷新页面就变脸。
- 落点：tryStartRoutine 启动公司链前写/清 work_busy 标签；标签走 all_tags_ 自动持久化。
"""
from pathlib import Path

C = Path("src/EngineAdapter.cpp")
s = C.read_text(encoding="utf-8")

anchor = """    engine_->reroute(start->id);
    std::cout << "【日常链】启动 " << locationId << " -> " << start->id
              << " clock=" << clock << "\\n";
    return true;"""
assert s.count(anchor) == 1, f"anchor={s.count(anchor)}"

new = """    // 工作量当天抽一次（用户 1202 裁定：随机判）。整条公司链共用一个结果，
    // 种子含玩家名与天数：同一天重进/读档不变，换天才换。
    if (locationId == "company") {
        const std::string seedText = playerName_ + "|" + std::to_string(day) + "|company|workload";
        std::mt19937 rng(static_cast<std::mt19937::result_type>(
            std::hash<std::string>{}(seedText)));
        all_tags_.erase("work_busy");
        if (rng() % 2 == 0) all_tags_.insert("work_busy");
    }

    engine_->reroute(start->id);
    std::cout << "【日常链】启动 " << locationId << " -> " << start->id
              << " clock=" << clock
              << (locationId == "company"
                      ? (all_tags_.count("work_busy") ? " 工作量=忙" : " 工作量=闲")
                      : "")
              << "\\n";
    return true;"""

s = s.replace(anchor, new, 1)
C.write_text(s, encoding="utf-8")
print("work_busy 随机判定已接入 tryStartRoutine")

# 检查 <random> 是否已 include
if "#include <random>" not in s:
    print("WARN: 缺 <random>")
else:
    print("OK: <random> 已存在")
