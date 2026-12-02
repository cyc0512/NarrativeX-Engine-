#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""家背景：四时刻同机位 + 时间流逝叠化（v7，2026-12-03）

1) 剧本里家的背景统一改成逻辑键 "home_time"，由引擎按世界时钟解析成
   home_day / home_dusk / home_evening / home_night。
2) qt_main：sceneStyle 加四档遮罩（四张图自带光感，遮罩只保证文字可读）；
   BackgroundWidget 在「两边都是 home_*」时走时间流逝模式：
   1500ms 长叠化、去掉中段暗幕、InOutSine 缓动 —— 观感就是阳光一点点暗、灯一点点亮。
3) 抵达页背景：locationSceneKey 增加 home 分支，四时刻各取各图。
"""
import json
from pathlib import Path

# ---------- 1. 剧本 ----------
P = Path("data/story_v1_home.json")
d = json.loads(P.read_text(encoding="utf-8"))
OLD = {"kitchen_dinner", "room_day", "apartment_eve", "night_room"}
n_old = 0
for k, v in d["nodes"].items():
    if v.get("background") in OLD:
        v["background"] = "home_time"
        n_old += 1
P.write_text(json.dumps(d, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
print(f"剧本：{n_old} 个节点的背景改为 home_time")

# ---------- 2. 引擎解析 ----------
C = Path("src/EngineAdapter.cpp")
s = C.read_text(encoding="utf-8")
old_engine = """    const std::string id = engine_->state().current_node;
    try {
        const auto& node = doc_.at("nodes").at(id);
        if (node.contains("background") && node["background"].is_string())
            return node["background"].get<std::string>();
    } catch (...) {}
    return "default";"""
new_engine = """    const std::string id = engine_->state().current_node;
    try {
        const auto& node = doc_.at("nodes").at(id);
        if (node.contains("background") && node["background"].is_string()) {
            const std::string bg = node["background"].get<std::string>();
            // "home_time"：家四时刻同一机位，按世界时钟解析成具体图。
            // 必须用 Locked 版本读时钟——本函数已持有 stateMutex_。
            if (bg == "home_time") {
                const int m = clockMinuteOfDayLocked();
                std::string win = "day";
                for (const auto& p : dayparts_) {
                    const bool wrap = p.from > p.to;
                    const bool hit = wrap ? (m >= p.from || m < p.to)
                                          : (m >= p.from && m < p.to);
                    if (hit) { win = p.window.empty() ? p.id : p.window; break; }
                }
                if (win == "dusk") return "home_dusk";
                if (win == "evening") return "home_evening";
                if (win == "night") return "home_night";
                return "home_day";  // morning(05-08) 与 day(08-17) 共用白天图
            }
            return bg;
        }
    } catch (...) {}
    return "default";"""
assert s.count(old_engine) == 1, f"engine anchor={s.count(old_engine)}"
C.write_text(s.replace(old_engine, new_engine, 1), encoding="utf-8")
print("引擎：home_time 解析已接入")

# ---------- 3. qt_main ----------
Q = Path("src/qt_main.cpp")
q = Q.read_text(encoding="utf-8")

# 3a. SceneStyle 四档
old_style = """    if (key == QStringLiteral("doll_fall"))      return SceneStyle{ QColor(6,10,20,70),    70,   QStringLiteral("#8a93c9"), QStringLiteral("#aab8ff"), 0, 0.84, false };"""
new_style = """    if (key == QStringLiteral("doll_fall"))      return SceneStyle{ QColor(6,10,20,70),    70,   QStringLiteral("#8a93c9"), QStringLiteral("#aab8ff"), 0, 0.84, false };
    // 家：四时刻同一机位，图本身已带光感，遮罩只压到「文字可读」为止。
    if (key == QStringLiteral("home_day"))       return SceneStyle{ QColor(10,12,20,55),   55,   QStringLiteral("#c9a86a"), QStringLiteral("#fff2d8"), 0, 0.86, true  };
    if (key == QStringLiteral("home_dusk"))      return SceneStyle{ QColor(30,16,6,70),    70,   QStringLiteral("#e0a866"), QStringLiteral("#ffd9a0"), 0, 0.86, true  };
    if (key == QStringLiteral("home_evening"))   return SceneStyle{ QColor(20,12,8,85),    85,   QStringLiteral("#d8a86a"), QStringLiteral("#ffcf96"), 0, 0.88, true  };
    if (key == QStringLiteral("home_night"))     return SceneStyle{ QColor(6,8,20,105),    105,  QStringLiteral("#8a93c9"), QStringLiteral("#aab8ff"), 0, 0.90, true  };"""
assert q.count(old_style) == 1, f"style anchor={q.count(old_style)}"
q = q.replace(old_style, new_style, 1)

# 3b. setScene：时间流逝模式
old_set = """    void setScene(const QString& key) {
        if (key == sceneKey_) return;
        prevBg_ = bg_;
        loadScene(key);
        fadeAnim_->stop();
        fadeValue_ = 0.0;
        fadeAnim_->start();
    }"""
new_set = """    void setScene(const QString& key) {
        if (key == sceneKey_) return;
        // 家的四时刻是同机位同陈设，切的是"时间"不是"地点"：
        // 走长叠化、去掉中段暗幕，观感就是阳光一点点暗下去、灯一点点亮起来。
        const bool lapse = sceneKey_.startsWith(QStringLiteral("home_"))
                        && key.startsWith(QStringLiteral("home_"));
        prevBg_ = bg_;
        loadScene(key);
        fadeAnim_->stop();
        fadeAnim_->setDuration(lapse ? 1500 : 650);
        fadeAnim_->setEasingCurve(lapse ? QEasingCurve::InOutSine : QEasingCurve::InOutQuad);
        dipScale_ = lapse ? 0.0 : 0.32;
        fadeValue_ = 0.0;
        fadeAnim_->start();
    }"""
assert q.count(old_set) == 1, f"setScene anchor={q.count(old_set)}"
q = q.replace(old_set, new_set, 1)

# 3c. 暗幕用 dipScale_
old_dip = """            const qreal dip = (1.0 - qAbs(2.0 * f - 1.0)) * 0.32;"""
new_dip = """            const qreal dip = (1.0 - qAbs(2.0 * f - 1.0)) * dipScale_;"""
assert q.count(old_dip) == 1, f"dip anchor={q.count(old_dip)}"
q = q.replace(old_dip, new_dip, 1)

# 3d. 成员
old_mem = """    QString sceneKey_;
    qreal fadeValue_ = 1.0;"""
new_mem = """    QString sceneKey_;
    qreal fadeValue_ = 1.0;
    qreal dipScale_ = 0.32;   // 0 = 时间流逝模式（不压暗幕）"""
assert q.count(old_mem) == 1, f"mem anchor={q.count(old_mem)}"
q = q.replace(old_mem, new_mem, 1)

# 3e. 抵达页：家四时刻
old_loc = """static QString locationSceneKey(const QString& locationId, const QString& daypart) {
    QString suffix;"""
new_loc = """static QString locationSceneKey(const QString& locationId, const QString& daypart) {
    // 家：四时刻同机位，各取各图（黄昏与入夜分开，不并进 evening→night）
    if (locationId == QLatin1String("home")) {
        if (daypart == QLatin1String("dusk"))    return QStringLiteral("home_dusk");
        if (daypart == QLatin1String("evening")) return QStringLiteral("home_evening");
        if (daypart == QLatin1String("night"))   return QStringLiteral("home_night");
        return QStringLiteral("home_day");
    }
    QString suffix;"""
assert q.count(old_loc) == 1, f"loc anchor={q.count(old_loc)}"
q = q.replace(old_loc, new_loc, 1)

Q.write_text(q, encoding="utf-8")
print("qt_main：四档 SceneStyle / 时间流逝叠化 / 抵达页家背景 已接入")
