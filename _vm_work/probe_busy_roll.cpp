// 校验 work_busy 随机判定：判定与文案一致；同种子可复现（同名重跑结果相同）
#include <iostream>
#include <string>
#include "EngineAdapter.h"

int main(int argc, char** argv) {
    const std::string name = argc > 1 ? argv[1] : "busyprobe";
    EngineAdapter e("../data/story_v1_home.json");
    e.createNewPlayer(name);
    e.travelTo("company");
    if (!e.tryStartRoutine("company")) { std::cout << name << " ROUTINE_NOT_STARTED\n"; return 2; }

    std::string all;
    for (int i = 0; i < 6; ++i) {
        for (const auto& pg : e.getCurrentNodePages()) all += pg.text + "\n";
        if (e.getCurrentNode() == "rt_company_linruxi") break;
        if (e.getCurrentOptions().empty()) break;
        e.processInput("1");
    }
    for (const auto& pg : e.getCurrentNodePages()) all += pg.text + "\n";

    const bool busyText = all.find("忙的焦灼") != std::string::npos;
    const bool idleText = all.find("闲暇无事") != std::string::npos;
    const bool bare = all.find("{slot:") != std::string::npos;

    std::cout << name << " node=" << e.getCurrentNode()
              << " busy=" << (busyText ? 1 : 0)
              << " idle=" << (idleText ? 1 : 0)
              << " bare=" << (bare ? 1 : 0) << "\n";
    if (bare) { std::cout << "  [FAIL] 槽位 token 未替换\n"; return 1; }
    if (busyText == idleText) { std::cout << "  [FAIL] 忙/闲应二选一\n"; return 1; }
    return 0;
}
