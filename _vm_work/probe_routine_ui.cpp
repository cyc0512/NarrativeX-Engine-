// v7 日常链 UI 层探针：起演切片 / 名牌立绘 / 自由输入 / 整链走通
#include <iostream>
#include <string>
#include <vector>
#include "EngineAdapter.h"

static int P = 0, F = 0;
static void ck(bool ok, const std::string& name, const std::string& extra = "") {
    if (ok) { ++P; std::cout << "  [OK] " << name << (extra.empty() ? "" : "  " + extra) << "\n"; }
    else    { ++F; std::cout << "  [FAIL] " << name << (extra.empty() ? "" : "  " + extra) << "\n"; }
}
static std::string joinPages(EngineAdapter& e) {
    std::string all;
    for (const auto& pg : e.getCurrentNodePages()) all += pg.text + "\n";
    return all;
}
// 点选项推进，最多 n 步，遇到 stop 或无可选项即停
static void walk(EngineAdapter& e, int n, const std::string& stop) {
    for (int i = 0; i < n; ++i) {
        if (!stop.empty() && e.getCurrentNode() == stop) return;
        if (e.getCurrentOptions().empty()) return;
        e.processInput("1");
    }
}

int main() {
    // A. 回家链 18:00 进门：应起演 rt_home_arrive（不是被切片挤掉）
    {
        std::cout << "== A 回家链 18:00 进门 ==\n";
        EngineAdapter e("../data/story_v1_home.json");
        e.createNewPlayer("probe_rtui_home");
        e.travelTo("home");
        ck(e.tryStartRoutine("home"), "回家链启动");
        std::cout << "     entry=" << e.getCurrentNode() << " clock=" << e.clockLabel() << "\n";
        ck(e.getCurrentNode() == "rt_home_arrive", "18:00 起演进门段", e.getCurrentNode());
        const std::string txt = joinPages(e);
        ck(txt.find("哥哥，回来了") != std::string::npos, "进门台词进正文");
        ck(e.isFreeInputAvailable(), "进门段开放自由输入");
        const auto pgs = e.getCurrentNodePages();
        ck(!pgs.empty() && pgs.back().speaker.find("木子因") != std::string::npos,
           "木子因台词页有名牌", pgs.empty() ? "" : pgs.back().speaker);
        ck(e.getCurrentNodePortraitExpr() == "peek", "进门立绘 peek", e.getCurrentNodePortraitExpr());
        ck(e.getCurrentBackgroundKey() == "home_dusk", "进门背景（18:00 黄昏）", e.getCurrentBackgroundKey());

        walk(e, 8, "rt_home_wakeup");
        ck(e.getCurrentNode() == "rt_home_wakeup", "走到醒来尾节点", e.getCurrentNode());
        ck(e.clockLabel().find("06:0") != std::string::npos, "跳到次日 06:0x", e.clockLabel());
        ck(!e.isFreeInputAvailable(), "醒来段不开放自由输入（纯旁白）");
    }

    // B. 公司链：门禁 → 早会 → 员工餐 → 林如夕（槽位 + 自由输入）
    {
        std::cout << "== B 公司链逐段 ==\n";
        EngineAdapter e("../data/story_v1_home.json");
        e.createNewPlayer("probe_rtui_company");
        e.travelTo("company");
        const bool started = e.tryStartRoutine("company");
        ck(started, "公司链启动");
        std::cout << "     entry=" << e.getCurrentNode() << " clock=" << e.clockLabel() << "\n";
        ck(e.getCurrentNode() == "rt_company_gate", "18:00 进公司起演门禁段", e.getCurrentNode());

        walk(e, 1, "");  std::cout << "     -> " << e.getCurrentNode() << "\n";
        walk(e, 1, "");  std::cout << "     -> " << e.getCurrentNode() << "\n";
        walk(e, 1, "");  std::cout << "     -> " << e.getCurrentNode() << "\n";

        if (e.getCurrentNode() == "rt_company_linruxi") {
            const std::string txt = joinPages(e);
            ck(e.isFreeInputAvailable(), "林如夕切片开放自由输入");
            ck(txt.find("前辈") != std::string::npos, "林如夕称前辈");
            ck(txt.find("{slot:") == std::string::npos, "槽位 token 已替换干净");
            ck(txt.find("闲暇无事") != std::string::npos || txt.find("忙的焦灼") != std::string::npos,
               "槽位取到有效取值");
        } else {
            ck(false, "应走到林如夕切片", e.getCurrentNode());
        }

        walk(e, 2, "");
        ck(e.getCurrentNode() == "rt_company_offwork", "走到下班尾节点", e.getCurrentNode());
    }

    std::cout << "结果: " << P << "/" << (P + F) << "\n";
    return F == 0 ? 0 : 1;
}
