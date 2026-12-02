#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""v7 日常链：把混在 narrator 里的角色台词拆到 npc_text，补立绘与背景。

动机：routine 节点此前是纯旁白（npc_text 空、speaker 空），
      导致 1) 立绘不出 2) 自由输入按钮不弹（isFreeInputAvailable 要求 speaker+npc_text）。
      拆出后木子因/林如夕成为真正的对话对象，玩家可在切片内自由输入。
不改任何机制代码，只改 data/story_v1_home.json 的 presentation。
"""
import json
from pathlib import Path

P = Path("data/story_v1_home.json")
d = json.loads(P.read_text(encoding="utf-8"))
ns = d["nodes"]

# node_id: (narrator, npc_text, speaker, portrait_expr, background)
NEW = {
    "rt_company_gate": (
        "【旁白】：刷卡机“滴”一声，闸门打开。\n【旁白】：你走进办公区，朝自己的工位走去。",
        "", "", "", "office",
    ),
    "rt_company_meeting": (
        "【旁白】：抵达工位，同往常一样给组里的员工开了个早会，你轻车熟路地将近期项目的任务分派好，摸了会鱼。",
        "", "", "", "office",
    ),
    "rt_company_lunch": (
        "【旁白】：饭间，公司今天的员工餐配置极为丰富（是你最讨厌的红烧鱼），甚至还给所有员工点了一杯蓝色鹿的咖啡（还有未如嚼蜡的毛豆烧肉）。",
        "", "", "", "office",
    ),
    "rt_company_linruxi": (
        "【旁白】：林如夕不时来你工位上“请求帮助”，你{slot:work_mood}，{slot:work_action}。",
        "前辈，这个表……我真的不太会填。",
        "林如夕", "", "office",
    ),
    "rt_company_offwork": (
        "【旁白】：窗外天色暗下来，时钟指向 18:00。\n【旁白】：你收拾好东西，走出了公司。",
        "", "", "", "office",
    ),
    "rt_home_arrive": (
        "【旁白】：门刚推开，一股热气裹着饭菜香扑过来。",
        "哥哥，回来了？饭还热着。",
        "木子因", "peek", "kitchen_dinner",
    ),
    "rt_home_goodnight": (
        "【旁白】：吃过饭，你把碗筷收拾停当，她一直跟在你身后。",
        "哥哥，今天……累不累？",
        "木子因", "peek", "kitchen_dinner",
    ),
    "rt_home_company": (
        "【旁白】：你坐在桌边处理没看完的文件，她抱着膝盖坐在旁边，安静地翻自己的课本。",
        "哥哥，今天累吗？",
        "木子因", "calm", "room_day",
    ),
    "rt_home_sleep": (
        "【旁白】：她替你收好桌上的东西，又把热水推到你手边。",
        "早点睡，好不好？",
        "木子因", "affection", "night_room",
    ),
    "rt_home_night": (
        "【旁白】：你和木子因道了声晚安，回到自己的房间。\n【旁白】：躺在床上，一天的劳累让你很快闭眼。",
        "……晚安，哥哥。",
        "木子因", "calm", "night_room",
    ),
    "rt_home_wakeup": (
        "【旁白】：清晨的阳光透过窗户照射在你的脸上。\n【旁白】：你的意识渐渐苏醒，朦胧地睁开双眼。\n【我】：又是新的一天啊…",
        "", "", "", "room_day",
    ),
}

missing = [k for k in NEW if k not in ns]
if missing:
    raise SystemExit("缺节点: " + ", ".join(missing))

for nid, (narr, npc, spk, expr, bg) in NEW.items():
    n = ns[nid]
    pres = n.setdefault("presentation", {})
    pres["narrator"] = narr
    pres["npc_text"] = npc
    pres["speaker"] = spk
    if expr:
        pres["portrait_expr"] = expr
    else:
        pres.pop("portrait_expr", None)
    # 顶层 speaker 与 presentation 保持一致，供 isFreeInputAvailable / npcProfileKey 判人设
    n["speaker"] = spk
    if bg:
        n["background"] = bg

P.write_text(json.dumps(d, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

# 自检
d2 = json.loads(P.read_text(encoding="utf-8"))
for nid, (_, npc, spk, expr, _) in NEW.items():
    p = d2["nodes"][nid]["presentation"]
    assert p["npc_text"] == npc and p["speaker"] == spk, nid
print("routine 台词拆分完成，节点数 =", len(d2["nodes"]))
free = [k for k, v in d2["nodes"].items() if v.get("routine") and v["presentation"].get("npc_text")]
print("可自由输入的日常节点:", ", ".join(free))
