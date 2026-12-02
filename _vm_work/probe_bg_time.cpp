// 验证家的四时刻背景解析：同一节点、不同世界时钟 → 四张不同图
#include <iostream>
#include <string>
#include "EngineAdapter.h"

static int P = 0, F = 0;
static void ck(bool ok, const std::string& name, const std::string& got) {
    if (ok) { ++P; std::cout << "  [OK] " << name << "  " << got << "\n"; }
    else    { ++F; std::cout << "  [FAIL] " << name << "  " << got << "\n"; }
}

int main() {
    EngineAdapter e("../data/story_v1_home.json");
    e.createNewPlayer("probe_bg_time");
    e.travelTo("home");
    if (!e.tryStartRoutine("home")) { std::cout << "ROUTINE_NOT_STARTED\n"; return 2; }
    std::cout << "节点=" << e.getCurrentNode() << " 时钟=" << e.clockLabel() << "\n";

    ck(e.getCurrentBackgroundKey() == "home_dusk", "18:00 黄昏 → home_dusk", e.getCurrentBackgroundKey());

    // 推进到入夜（20:00）
    e.advanceWorldMinutes(120);
    std::cout << "时钟=" << e.clockLabel() << "\n";
    ck(e.getCurrentBackgroundKey() == "home_evening", "20:00 入夜 → home_evening", e.getCurrentBackgroundKey());

    // 推到次日 02:00（深夜）
    e.advanceWorldMinutes(6 * 60);
    std::cout << "时钟=" << e.clockLabel() << "\n";
    ck(e.getCurrentBackgroundKey() == "home_night", "次日 02:00 深夜 → home_night", e.getCurrentBackgroundKey());

    // 推到同日 09:00（白天）
    e.advanceWorldMinutes(7 * 60);
    std::cout << "时钟=" << e.clockLabel() << "\n";
    ck(e.getCurrentBackgroundKey() == "home_day", "09:00 白天 → home_day", e.getCurrentBackgroundKey());

    std::cout << "结果: " << P << "/" << (P + F) << "\n";
    return F == 0 ? 0 : 1;
}
