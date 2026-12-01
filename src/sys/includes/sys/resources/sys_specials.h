/*
【模块职责】特殊指令链条库（schema 3）与 NVS 活跃进度管理；统一所有特殊指令为有序链条（原纯特殊即 1 步链条）。
【概率与互斥】空闲态各链条独立掷骰 first_bp（多命中均匀随机选 1）；活跃态严格互斥，仅结算当前链条
min(10000, first_bp + miss_count * increment_bp)，抽歪累加 miss_count，命中后推进并清零 miss_count，
走完最后一步归空闲可重复触发。编辑/删除/重排与进行中链条互斥（返回 STATE_CONFLICT）。
【线程约束】仅 Arduino 主循环调用；展示快照归提醒出口。
*/
#pragma once
#include "sys/resources/sys_prescript.h"

enum class SpecialCommitAction : uint8_t
{
    None = 0,
    Advance = 1,
    Miss = 2,
    Reset = 3,
};

/** 预选令牌；选择不修改进度，接收方准备好快照后由 commit() 原子提交到 NVS。 */
struct PrescriptSelection
{
    SystemLang_t lang = LANG_ZH;
    SpecialCommitAction action = SpecialCommitAction::None;
    PrescriptId expected_active_chain;
    PrescriptId expected_next_step;
    uint16_t expected_miss_count = 0;
    PrescriptId next_active_chain;
    PrescriptId next_step;
    uint16_t next_miss_count = 0;
    uint32_t state_revision = 0;
    uint32_t rules_revision = 0;
};

/** 链条元数据视图（用于创建/修改链条头信息）。 */
struct SpecialChainMeta
{
    PrescriptId id;
    String code;
    String name;
    uint16_t first_bp = 0;
    uint16_t increment_bp = 0;
    bool enabled = true;
};

/** 链条完整数据结构（内存驻留于 PSRAM，步骤按数组顺序触发）。 */
struct SpecialChain
{
    PrescriptId id;
    SysPsramString code;
    SysPsramString name;
    uint16_t first_bp = 0;
    uint16_t increment_bp = 0;
    bool enabled = true;
    SysPsramVector<PrescriptContent> steps;
};

/** 当前语言运行期活跃链条状态（持久化于 NVS 命名空间 spc_state）。 */
struct SpecialActiveState
{
    PrescriptId active_chain;
    PrescriptId next_step;
    uint16_t miss_count = 0;
    bool isActive() const { return !active_chain.empty(); }
};

/** PUSH.SEND 严格触发特殊链条的结果状态。 */
enum class SysSpecialSelectStatus : uint8_t
{
    Ok = 0,
    NotFound = 1,
    StepNotFound = 2,
    EmptyChain = 3,
    OutOfMemory = 4,
};

class SysSpecials
{
    SystemLang_t current_lang_ = LANG_ZH;

public:
    /** 加载指定语言特殊库（自动迁移旧 schema 2 → schema 3），并从 NVS 恢复活跃链条状态。 */
    void begin(SystemLang_t lang);

    SystemLang_t loadedLang() const { return current_lang_; }
    bool isLoaded(SystemLang_t lang) const;
    bool ready(SystemLang_t lang) const;
    PrescriptId libraryId() const;
    uint32_t revision() const;

    /** 链条只读查询（仅借用至下一次编辑或重载）。 */
    size_t chainCount() const;
    const SpecialChain *chainAt(size_t index) const;
    const SpecialChain *findChain(const PrescriptId &id) const;
    const SpecialChain *findChainByQuery(const String &query) const;
    const SpecialActiveState &activeState() const;
    bool isActiveChain(const PrescriptId &chain_id) const;
    int activeNextStepIndex(const SpecialChain &chain) const;

    /** 随机抽取：空闲态独立结算各非空启用链条 first_bp；活跃态互斥按抽歪保底递增结算。 */
    bool selectRandom(PrescriptContent &out, PrescriptSelection &selection) const;
    /** 兼容旧调用的强制触发（按链条 UUID 或 code 从第 0 步开始，未知目标构造检索失败快照）。 */
    bool selectForced(const String &id, PrescriptContent &out, PrescriptSelection &selection) const;
    /**
     * PUSH.SEND 严格触发：接受链条 UUID 或短代号 code；
     * - step_id 非空时按步骤 UUID 触发；
     * - 否则 step_index >= 0 时按下标触发；
     * - 否则 use_continue=true 且当前链条正活跃时按 next_step 继续，否则从第 0 步开始。
     */
    SysSpecialSelectStatus selectTarget(const String &chain_query, const PrescriptId *step_id,
                                        int32_t step_index, bool use_continue,
                                        PrescriptContent &out, PrescriptSelection &selection) const;
    /** 验证预选未过期后原子写入 NVS 并更新内存进度；失败不改变状态。 */
    bool commit(const PrescriptSelection &selection);

    bool hasID(const String &id) const;
    bool textByID(const String &id, String &out) const;

    /** 导出完整 schema 3 特殊库 JSON（绝不含 NVS 运行期进度）。 */
    SysOpResult exportLibrary(SystemLang_t lang, JsonDocument &out) const;
    /** 整库替换（schema 3 + library_id + expected_revision 乐观锁）。 */
    SysOpResult replaceLibrary(const JsonDocument &document, uint32_t expected_revision);
    SysOpResult replaceLibrary(SystemLang_t lang, const JsonDocument &document, uint32_t expected_revision);

    /** 链条与步骤增删改查及重排（均与当前活跃链条严格互斥，活跃时返回 STATE_CONFLICT）。 */
    SysOpResult saveChain(SystemLang_t lang, const SpecialChainMeta &meta, bool has_name, bool has_code,
                          bool clear_code, bool has_first_bp, bool has_increment_bp, bool has_enabled,
                          PrescriptId *out_id = nullptr);
    SysOpResult deleteChain(SystemLang_t lang, const PrescriptId &chain_id);
    SysOpResult addStep(SystemLang_t lang, const PrescriptId &chain_id, const PrescriptContent &item,
                        bool has_index, size_t insert_index, PrescriptContent *out_saved = nullptr,
                        size_t *out_index = nullptr);
    SysOpResult updateStep(SystemLang_t lang, const PrescriptId &chain_id, const PrescriptId &step_id,
                           const PrescriptContent &updated);
    SysOpResult deleteStep(SystemLang_t lang, const PrescriptId &chain_id, const PrescriptId &step_id);
    SysOpResult reorderSteps(SystemLang_t lang, const PrescriptId &chain_id,
                             const SysPsramVector<PrescriptId> &ordered_step_ids);

    /** 手动重置当前语言的活跃链条进度回空闲态并写入 NVS。 */
    SysOpResult resetState(SystemLang_t lang);
};

extern SysSpecials sysSpecials;
