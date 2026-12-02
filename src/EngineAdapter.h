#pragma once
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <memory>
#include <deque>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <cstdint>
#include "nx.hpp"
#include "DatabaseManager.h"
#include "json.hpp"

class AiSelector;

// 单页台词的角色归属：旁白 / 木子因（NPC）/ 我（玩家）
enum class PageRole { Narrator, Npc, Player };

// 一页可显示的剧情文本，携带“谁在说话”的信息
struct StoryPage {
    std::string text;
    PageRole role = PageRole::Narrator;
    std::string speaker; // 解析后的名牌显示名：旁白 / 木子因 / 我
};

// 单步结果（Qt 版用；终端版只用 processInput 返回的 reply）
struct StepResult {
    std::string reply;
    std::string fromNode;
    std::string toNode;
    std::string layer;       // L0 / L1 / L2 / fallback / normal
    std::string speaker = "木子因"; // 被回复节点的说话人：木子因/老板/客户/广播
    bool moved = false;
    bool isNormal = false;
    std::string newTag;
};

struct EndingEntry {
    std::string id;            // ending 节点 id
    std::string hint;          // presentation.hint
    std::string background;    // 节点顶层 background 键
    std::string narrator;      // presentation.narrator
    std::int64_t firstSeq = 0; // >0 = 已收录（跨所有存档取最小首次 seq）；0 = 未收录
};
struct CharacterEntry {
    std::string name;          // "木子因" / "客户" / "老板" / "广播"
    std::string note;          // 一句话描述（中文，贴合剧情）
    bool met = false;          // 跨所有存档是否接触过
};
struct ItemEntry {
    std::string id;            // 道具 id（与剧本 effects.add_items 一致）
    std::string name;          // 道具名称
    std::string desc;          // 一句话描述
    std::string clue;          // 信息正文（详情页逐字展示；供未来隐藏节点按线索判定）
    std::string image;         // 可选配图（相对 assets/ 路径）
    std::string unlock_tag;    // 预留：命中线索时打到的标签
};

// ---- 主线片段门控（2026-11-27）----
// 主线段按"到特定地点 + 与特定 NPC 对话"启动，与时间线解耦。
// 一个地点可能挂多个可启动片段（不同 NPC / 不同前置条件），由剧本节点字段声明。
struct SegmentGate {
    std::string segment;        // 片段 id
    std::string entryNode;      // 入口节点 id
    std::string location;       // 需要的所在地
    std::string npc;            // 需要对话的 NPC
    bool lockMap = false;       // 进入该片段后是否锁地图
};

// ---- 世界 NPC 覆盖层（2026-11-26）----
// 背景人物，不与主线角色混用；由地点 + 时段 + 可见性 + 稀有度抽取。
struct WorldNpcSpawn {
    std::string id;
    std::string name;
    std::string role;
    std::string openingLine;
    std::vector<std::string> events;
};

// ---- 逐 NPC 关系（2026-11-28）----
struct NpcBaseline {
    int affinity = 50;
    int trust = 50;
    std::string stage = "stranger";
    std::string persona_line;
    std::string reaction_style;
    // 特殊交互（可攻略升级）：命中关键词 → stage 升级并进入续玩链
    std::vector<std::string> special_keywords;
    std::string special_stage;
    int special_aff_delta = 0;
    int special_trust_delta = 0;
};
// 关系只读视图：prompt 语气注入（#255）消费这个，不直接摸 GameState。
struct NpcRelationView {
    int affinity = 50;
    int trust = 50;
    bool affinity_low = false;
    bool trust_low = false;
    std::string tone;      // 作者显式覆盖
    std::string stage;
    std::string progress_node;
    bool known = false;    // true = 存档里有这条关系或 baseline 命中
};

// ---- 澄清追问机制（2026-11-24）----
// 一轮判定的结果。P0 探针扩展为结构化字段；tag 保留为 primary_emotion 的兼容别名。
struct TagVerdict {
    std::string tag = "none";                       // 兼容旧链路 = primary_emotion
    std::string primary_emotion = "neutral";
    std::vector<std::string> secondary_emotions;
    double intensity = 0.0;
    double confidence = 0.0;
    std::string target = "npc";
    std::string style = "unknown";
    std::string intent = "other";
    std::string risk_level = "none";
    std::vector<std::string> risk_tags;
    std::string npc_emotion = "neutral";
    std::string strategy = "fallback";
    std::string probe_type = "none";
    std::string archetype = "";
    std::string expression = "neutral_face";
    std::string gesture = "none";
    std::string tts_style = "low_calm";
    std::string portrait_expr = "";
    std::string gesture_hint = "";
    std::string tts_hint = "";
};
// 待定池中的一轮：玩家原话 + 该轮判定。权重按轮距衰减累积。
struct ClarifyTurn {
    std::string input;
    std::string tag;
    double confidence = 0.0;
};

class EngineAdapter {
public:
    explicit EngineAdapter(const std::string& storyPath);
    ~EngineAdapter();

    // ---- 与 GameEngine 同名同签名 ----
    bool ready() const;
    std::string lastError() const;

    void createNewPlayer(const std::string& name);
    bool loadExistingPlayer(const std::string& name);

    // 返回带角色标记的分页：旁白 / 木子因 交替出现（玩家自己的输入由 UI 以“我”呈现）
    std::vector<StoryPage> getCurrentNodePages();
    std::vector<std::string> getCurrentOptions();
    bool isGameOver();
    std::string getCurrentNode() const;
    int getCurrentTimeline() const;              // 当前节点的有效时间线位置（动态节点取触发锚点的 timeline）
    std::string getCurrentNodeSpeaker() const;   // 当前节点 npc_text 的说话人（木子因/老板/客户/广播）
    std::string getCurrentNodePortraitExpr() const;  // 节点强制立绘变体（如 school），空=按标签派生

    std::string processInput(const std::string& input);   // 终端版
    std::string getLastAiReply();
    std::string getLastPlayerInput() const;               // 最近一次玩家输入（UI 以“我”展示）

    void applyPenalty(int penalty);

    std::vector<DatabaseManager::SaveInfo> getAllSaves();
    void deleteSaveData(const std::string& name);

    // ---- 新增（Qt 版用）----
    bool isFreeInputAvailable() const;
    bool isFreeInputMandatory() const;   // v4：该节点必须由玩家自由回答，禁止「点击继续」跳过
    void advance();
    StepResult step(const std::string& input);
    void persist();

    // 当前节点对应的背景键（优先读剧本 background 字段，无则退化到 default）
    std::string getCurrentBackgroundKey() const;

    // 标签管理基础接口
    void markChainCompleteIfTail(const nx::NodeSpec* node);
    void addTag(const std::string& tag);
    void removeTag(const std::string& tag);
    bool hasTag(const std::string& tag) const;
    std::vector<std::string> getAllTags() const;

    // 结局 / 角色图鉴：跨存档并集，纯只读推导（不写库、不改 GameState）。
    std::vector<EndingEntry> getEndingGallery() const;
    std::vector<CharacterEntry> getCharacterGallery() const;
    // 背包：仅当前存档已获得的道具，关联 data/items.json 元数据（不写库、不改 GameState）
    std::vector<ItemEntry> getInventory() const;
    // 世界 NPC：按地点 / 时段 / 天数确定性抽取背景人物，不写剧情节点、不改 GameState
    std::vector<WorldNpcSpawn> sampleWorldNpcs(const std::string& locationId,
                                               const std::string& daypart, int day);

    // ---- 主线片段（v5，与时间解耦）----
    std::string getLocation() const;
    // 仅探针用：返回该说话人命中的 profile 键与 persona 首句，用于核对"每个角色一一对应"。
    // 正常游戏流程不调用；FS_SELFTEST 用它把全部说话人打一遍。
    // 仅探针用：最近的情绪轨迹 + 当前标签集合（核对"情绪只进滚动槽、不进 tags"）
    std::string debugEmotionTrail() const;
    std::string debugProfileOf(const std::string& speaker) const;                       // 当前所在地 id
    // 仅探针用：返回某节点剧本里写的 time_cost（分钟）；-1 = 没写，按 world_clock 规则推导。
    int debugTimeCostOf(const std::string& nodeId) const;
    // 仅探针用：返回某节点第 idx 个选项的 advance_minutes（1 起）；-1=未写，-2=越界。
    int debugOptionAdvance(const std::string& nodeId, int idx) const;
    // 逐 NPC 关系：只读视图给 prompt 用；ensure 在路人首次交互时打底；探针打印全表。
    NpcRelationView relationshipOf(const std::string& speakerOrKey) const;
    void ensureRelationshipFor(const std::string& speakerOrKey);
    void retireWorldNpc(const std::string& npcId);   // 一轮交互后移出本地点抽取池
    std::string debugRelationships() const;
    std::string debugToneOf(const std::string& speaker) const;   // 档位派生的语气备注（探针）
    std::string debugViolationChain(const std::string& speaker) const;  // 违规链查表（探针）
    void debugForceViolation(const std::string& speaker, int n);        // 仅探针：设违规计数
    std::string debugPromptOf(const std::string& speaker);               // 仅探针：打印该说话人的实际 prompt（不调 API）
    std::string debugPromptForCurrentNode();                              // 仅探针：打印当前节点真实使用的 prompt（不调 API）
    std::string debugPenaltyEntry(const std::string& speaker);          // 仅探针：查惩罚入口
    // 仅探针：模拟特殊交互关键词命中并返回升级后入口（空=未命中）
    std::string debugSpecialUpgrade(const std::string& speaker, const std::string& input);

    // ---- P0 探针：结构化判定 + 风险闸（仅探针调用，生产链路不读）----
    TagVerdict probeClassify(const std::string& userInput,
                             const std::string& npcState,
                             bool dryRun = true,
                             const std::string& npcKey = "");
    std::string probeDecision(const TagVerdict& v);
    std::string getCurrentNodeId() const;                  // 当前节点 id（诊断/UI 判断用）
    void setLocation(const std::string& locationId);       // 前往地点（不改节点/不调 API、不计时）

    // ---- 世界时钟（2026-11-27，背景层）----
    // 口径：时间只营造"世界在流动"的现实感，不是玩家要计算的资源，因此 UI 只显示
    // 日期/钟点/时段，不显示剩余时间与"赶不上"的代价提示。
    // world_minutes 相对 data/world_clock.json 的 epoch 累加；推进点只有节点推进、
    // 地点移动、显式等待三处。
    int worldMinutes() const;                     // 相对 epoch 的累计分钟
    int clockMinuteOfDay() const;                 // 当前时刻（0-1439），夜间门禁用
    void advanceWorldMinutes(int minutes);        // 显式流逝（等待/休息/睡去）
    std::string clockDateLabel() const;           // "10月26日"
    std::string clockTimeLabel() const;           // "06:30"
    std::string clockLabel() const;               // "10月26日 · 06:30"
    std::string daypartId() const;                // 玩家可见的 7 档 id（早晨/中午/午后…）
    std::string daypartWindowId() const;          // 给 NPC 时间窗与背景图用的 5 档 window id
    std::string daypartText() const;              // 清晨/白日/黄昏/夜晚/深夜
    int worldDay() const;                         // 第几天（起点 = 1）
    int travelMinutesTo(const std::string& locationId) const;  // 当前所在地→目标的路程分钟
    int travelTo(const std::string& locationId);  // 移动：改所在地并按距离推进时间；返回耗时，-1=未移动；-2=已离职禁入
    // 旷工链：按世界时钟 + 事件标记触发预警/离职/回家节点；返回是否发生了跳转
    bool checkAbsenceWarnings();
    bool checkTimeTriggers();     // 世界时钟越过 trigger.min_world_minutes 后显式拉入节点
    bool consumeAbsenceInterrupt();   // UI 取走「刚被旷工链打断」标记
    std::string getCurrentSegment() const;                 // 当前节点所属片段 id（空=不在片段中）
    bool isMapLocked() const;                              // 当前节点片段是否锁地图
    // 查询某地可与某 NPC 对话启动的主线片段入口（只读；由剧本 segment/location/npc 字段声明）
    std::vector<SegmentGate> getSegmentEntries(const std::string& locationId,
                                               const std::string& npc) const;
    // 尝试启动片段：校验 location + npc 门控后 reroute 到入口节点；返回是否成功
    bool tryStartSegment(const std::string& locationId, const std::string& npc);

    // ---- v7 日常链 routine（2026-12-02）----
    // 进入公司/家时的仲裁：该地点若有任一剧情链入口此刻可触发，返回 false（让剧情链先走）；
    // 否则启动该地点的日常链（按当前钟点选 slice 起演），返回 true。
    bool tryStartRoutine(const std::string& locationId);
    // 日常链切片边界检查：当前处于 routine 节点且可抢占时，扫 time_triggered 固定链
    // 与 preempt_story 动态链，命中则让位剧情链（中断且不恢复）。返回是否发生了跳转。
    bool checkRoutinePreempt();
    // routine tail 节点写 routine_done:<routine_id>@D<n> 标记，每天独立、按天复用。
    void markRoutineCompleteIfTail(const nx::NodeSpec* node);
    // 当前节点是否属于日常链（UI 据此判断演出中抢占）。
    bool isInRoutine() const;

    // ---- 自由探索态（v5.1）----
    // 地点场景旁白：按"天|地点|时段|同行"缓存；失败或未配置 API 时回退地点 brief，不阻塞进页。
    // 返回 1–3 句第二人称叙述（"你"），心理活动不由旁白承担。
    // present = 此刻"碰见的人"（相遇 NPC），与 companion（被你邀请同行的家人/朋友）分开：
    // 旁白要能写出他们在场，但不能把他们当同行者。
    std::string generateSceneNarration(const std::string& locationId,
                                       const std::string& daypart,
                                       const std::string& companion,
                                       int day,
                                       const std::string& present = std::string(),
                                       const std::string& scene = std::string(),
                                       const std::string& daypartLabel = std::string());
    // 当前节点的 on_exit 标记（"explore" = 演完回抵达页）；空串表示按普通节点继续
    std::string getCurrentOnExit() const;
    // 该地点该 NPC 是否带可进入的支线（world_npcs 内联 story）
    bool hasNpcStory(const std::string& locationId, const std::string& npc) const;
    // 进入某 NPC 的支线入口节点；返回是否成功
    bool startNpcStory(const std::string& locationId, const std::string& npc);
    // 仅截图/回归钩子：临时授予道具以渲染背包（正常玩法不调用）
    void grantItemsForShot(const std::vector<std::string>& ids);
private:
    // 把 world_npcs.json 里各 NPC 的 story.nodes 加前缀合并进主剧本 JSON 文本
    std::string mergeWorldNpcStories(const std::string& storyText);
    // ---- 世界时钟（2026-11-27）----
    struct DaypartRule {
        std::string id;        // 玩家可见档位 id
        std::string label;     // 玩家可见档位文字（早晨/中午/午后/下午/傍晚/深夜/凌晨）
        std::string window;    // 映射到 NPC / 背景用的 5 档 window（morning/day/dusk/evening/night）
        int from = 0;
        int to   = 0;
    };
    void loadWorldClock();
    int clockMinuteOfDayLocked() const;    // 0..1439（调用方持 stateMutex_）
    int dayOffsetLocked() const;           // 经过的整天数（0 = 起点当天）
    std::string clockDateLabelLocked() const;
    std::string storyPath_;
    bool ready_ = false;
    std::string loadError_;

    // ---- 世界时钟（2026-11-27，data/world_clock.json）----
    int    epochMinute_ = 1080;       // 起点时刻（18:00 = 1080；由 world_clock.json 覆盖）
    int    epochMonth_  = 10;
    int    epochDay_    = 26;
    int    minutesPerKm_ = 10;
    int    costNodeSameScene_ = 5;
    int    costNodeSceneChange_ = 30;
    double kmPerMapWidth_ = 15.0;
    double mapAspect_ = 0.6667;       // 底图 高/宽
    std::vector<DaypartRule> dayparts_;
    std::unordered_map<std::string, std::pair<double, double>> locNorm_;   // 地点 → 归一化坐标
    nlohmann::json doc_;          // 剧本原始 JSON（用于读取 background 等展示字段，内核不感知）

    std::unique_ptr<nx::Catalog> catalog_;
    std::unique_ptr<nx::NarrativeEngine> engine_;
    std::unique_ptr<DatabaseManager> db_;
    std::unique_ptr<AiSelector> selector_;

    std::string playerName_;
    std::string lastAiReply_;
    std::string lastPlayerInput_;
    // fallback 是共享兜底节点，本身写死 speaker=木子因。世界 NPC / 主线角色误入 fallback 时，
    // 记住原说话人；本轮即时反应、翻页名牌、下一轮判定都继续挂在他身上，防止串回默认木子因。
    // 仅运行态，不入存档。
    std::string fallbackSpeakerOverride_;
    std::deque<std::pair<std::string, std::string>> history_;

    mutable std::mutex stateMutex_;
    std::atomic<int> inflight_{0};
    // 世界 NPC：按天记录已抽到的背景人物，实验版不入存档
    std::unordered_map<int, std::unordered_set<std::string>> worldNpcSpawned_;
    // 本局已被抽出过的人：抽取时优先给没抽过的（见一个少一个，避免总是那几张熟脸）
    std::unordered_set<std::string> worldNpcSeen_;
    // 同一天同地点同时段的结果缓存：重新进页要看到同一批人，而不是被判"已抽过"后空场
    std::unordered_map<std::string, std::vector<WorldNpcSpawn>> worldNpcCache_;
    // 地点旁白缓存：键 = 天|地点|时段|同行，同键不重复调 API（跨存档共享，纯展示文本）
    std::unordered_map<std::string, std::string> narrationCache_;
    // 支线入口表：键 = "地点|NPC名"，值 = 合并后的入口节点 id（wn.<npcId>.<entry>）
    std::unordered_map<std::string, std::string> npcStoryEntry_;
    // ---- 逐 NPC 关系 baseline（2026-11-28）----
    std::unordered_map<std::string, NpcBaseline> npcBaselines_;          // key → baseline
    std::unordered_map<std::string, std::string> npcNameToKey_;          // 说话人名 / id → key
    int relAffEnter_ = 50, relAffExit_ = 55;
    int relTrustEnter_ = 50, relTrustExit_ = 55;
    std::string relAffLowNote_, relTrustLowNote_;
    void loadRelationshipConfig();
    std::string relKeyOf(const std::string& speakerOrKey) const;
    // ---- 违规惩罚链（2026-11-28）----
    nlohmann::json violationRules_;
    int violPenaltyAt_ = 2;
    bool violOnce_ = true;
    bool loadViolationRules();
    bool isPenaltyFired(const std::string& key, const std::string& penId) const;
    // 查表：该 NPC 在当前计数下应进入的惩罚链入口节点；空串=无惩罚。
    std::string penaltyEntryFor(const std::string& speakerOrKey);
    // 特殊交互：关键词命中 → 升级到长期 NPC，返回续玩链入口；空=未命中。
    std::string specialUpgradeFor(const std::string& speakerOrKey, const std::string& input);
    // 由关系档位派生一句"态度基调"备注（只进 prompt 语气，不改身份/人设/路由）。
    std::string relationshipToneNote(const std::string& speaker) const;
    void seedMainRelationships(nx::GameState& st);

    // ---- 澄清追问运行态（不入存档：单次会话的待定窗口）----
    bool clarifyOn_ = false;
    int clarifyMaxRounds_ = 5;
    double clarifyConfThreshold_ = 0.62;
    double clarifyDecay_ = 0.7;
    double clarifyEmitThreshold_ = 0.35;
    std::string clarifyInstruction_;
    std::unordered_map<std::string, std::string> clarifyExamples_;
    std::deque<ClarifyTurn> clarifyTurns_;
    std::string lastClarifyQuestion_;

    // ---- P0 探针资产（data/taxonomy.json + risk_policy.json + behavior_policy.json）----
    nlohmann::json probeTaxonomy_;
    nlohmann::json probeRiskPolicy_;
    nlohmann::json probeBehavior_;
    nlohmann::json probeEmotionPolicy_;
    nlohmann::json probeExpressionMap_;
    bool probeLoaded_ = false;
    void loadProbePolicies();
    void applyEmotionPolicy(const std::string& npcKey, TagVerdict& v);
    void applyExpressionMap(const std::string& npcKey, TagVerdict& v);
    void logProbeEvent(const std::string& kind, const std::string& input,
                       const TagVerdict& v, const std::string& decision);

    bool loadStory();
    std::string resolveDataPath(const std::string& rel) const;
    static std::string stripDotdot(const std::string& p);
    static bool fileReadable(const std::string& p);

    std::string generateReplyForNode(const nx::NodeSpec& node,
                                     const std::string& userInput,
                                     const std::string& extra_tag = "",
                                     bool dryRun = false);
    // 节点跳转时：针对玩家上一句话生成一句即时反应，不替代目标节点的固定台词。
    std::string generateTransitionReaction(const nx::NodeSpec& node,
                                           const std::string& userInput,
                                           const std::string& extra_tag = "");
    static std::vector<std::string> splitByBlankLine(const std::string& s);
    std::vector<StoryPage> buildPages(const std::string& narrator,
                                      const std::string& npcText,
                                      const std::string& npcSpeaker);
    void pushHistory(const std::string& user, const std::string& reply);

    // 重建 engine_（createNewPlayer / loadExistingPlayer 用）
    void rebuildEngine(nx::GameState st);
    // 存放标签的上下文，键是标签ID，值是当时发生的情景
    // 注：原 tag_contexts_ 只写不读（死字段），2026-11-27 随情绪通道拆分删除。
    std::unordered_set<std::string> all_tags_; // 唯一真相源（事实 + 心理；情绪不在这里）

    // ---- 情绪 / 心理（2026-11-27）----
    // 瞬时情绪滚动槽：只给本轮语气用，不进门控、不进路由。带 seq 是为了让心理沉淀可复现。
    std::deque<std::pair<std::string, long long>> emotions_;
    struct PsycheRule { std::string emotion, psyche; std::vector<std::string> removes; };
    bool psycheEnabled_ = false;      // data/psyche_rules.json 的 enabled，默认关闭
    int  psycheWindow_ = 12;
    int  psycheThreshold_ = 3;
    int  psycheMax_ = 6;
    int  maxEmotionMarks_ = 10;
    std::vector<PsycheRule> psycheRules_;
    void loadPsycheRules();
    void pushEmotionLocked(const std::string& tag);   // 调用方持 stateMutex_
    void sedimentPsyche(const std::string& npc);      // 情绪沉淀（只打标签，不跳节点）
    // 大模型判定标签的函数
    std::string detectTag(const std::string& userInput, const std::string& npcState);
    // 澄清追问：带置信度的判定 + 5 轮加权窗口（配置 data/clarify_config.json）
    TagVerdict detectTagDetailed(const std::string& userInput, const std::string& npcState);
    bool clarifyEnabled() const;
    void loadClarifyConfig();

    void pushClarifyTurn(const std::string& input, const TagVerdict& v);
    void clearClarify();
    // 返回 true 表示本轮应追问：设置 lastClarifyQuestion_ 并把标签决策挂起
    bool shouldClarify(const TagVerdict& v);
    // 从待定池按权重算出最终标签（轮距衰减 + 置信度），收敛时调用
    std::string resolveClarifyTag();
    // 生成追问台词（走角色 profile 语气 + 情绪，非机械复述）
    std::string generateClarifyQuestion(const std::string& speaker,
                                        const std::string& userInput,
                                        const std::string& npcState,
                                        const std::string& pendingTag);
    // v4 合规/事实守卫
    std::string detectViolation(const std::string& userInput, const std::string& speaker = "木子因");
    bool checkDollFacts(const std::string& userInput);

    // 剧情中断标记：旷工链 / 世界时钟锚点已 reroute，UI 还需切到游戏页
    bool absenceInterruptPending_ = false;
};
