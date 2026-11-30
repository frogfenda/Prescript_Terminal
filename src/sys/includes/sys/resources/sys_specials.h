/* 【模块职责】特殊库正文、触发器、链条和独立进度；展示快照归提醒出口。仅主循环调用。 */
#pragma once
#include "sys/resources/sys_prescript.h"
/** 预选令牌；选择不推进，接收方准备好快照后commit。chain为空时无需写进度。 */
struct PrescriptSelection {
    SystemLang_t lang = LANG_ZH;
    PrescriptId chain, expected, step;
    uint32_t revision = 0, rules_revision = 0;
};
/** PUSH.SEND 严格特殊触发的选择状态：区分未找到、链条已完结与内存不足。 */
enum class SysSpecialSelectStatus : uint8_t { Ok, NotFound, Completed, OutOfMemory };
class SysSpecials {
    SystemLang_t current_lang_ = LANG_ZH;
public:
    void begin(SystemLang_t lang);
    SystemLang_t loadedLang() const { return current_lang_; }
    bool isLoaded(SystemLang_t lang) const;
    bool ready(SystemLang_t lang) const;
    PrescriptId libraryId() const;
    uint32_t revision() const;
    size_t count() const;
    const PrescriptContent *at(size_t index) const;
    const PrescriptContent *find(const PrescriptId &id) const;
    bool isContentInUse(const PrescriptId &id) const;
    bool selectRandom(PrescriptContent &out, PrescriptSelection &selection) const;
    /** 保留旧SPC.FIRE从第一步开始的语义，同时接受UUID；未知ID生成检索失败快照。 */
    bool selectForced(const String &id, PrescriptContent &out, PrescriptSelection &selection) const;
    /** PUSH.SEND 严格触发：接受 UUID 或短别名；force_restart=false 按当前进度推进，未知 ID 返回 NotFound。 */
    SysSpecialSelectStatus selectTarget(const String &id, bool force_restart, PrescriptContent &out, PrescriptSelection &selection) const;
    /** 验证预选未过期，持久化成功才消费进度；失败不修改状态。 */
    bool commit(const PrescriptSelection &selection);
    bool hasID(const String &id) const;
    bool metaAt(uint16_t index, JsonDocument &out) const;
    bool textByID(const String &id, String &out) const;
    /** 导出完整 schema 2 特殊库（不含 LittleFS 中的设备链条进度）。 */
    SysOpResult exportLibrary(SystemLang_t lang, JsonDocument &out) const;
    /** 单条内容增删改（仅限当前已加载语言；被触发器/链条步骤引用时拒绝删除并返回 CONTENT_IN_USE）。 */
    SysOpResult addContent(SystemLang_t lang, const PrescriptContent &item, bool check_revision = false,
                           uint32_t expected_revision = 0, PrescriptContent *out_saved = nullptr);
    SysOpResult updateContent(SystemLang_t lang, const PrescriptContent &content, bool check_revision = false,
                              uint32_t expected_revision = 0);
    SysOpResult deleteContent(SystemLang_t lang, const PrescriptId &id, bool check_revision = false,
                              uint32_t expected_revision = 0);
    /** 整库编辑：同库UUID、版本、本库引用、概率和进度校验通过后同文件提交内容/规则。 */
    SysOpResult replaceLibrary(const JsonDocument &document, uint32_t expected_revision);
    SysOpResult replaceLibrary(SystemLang_t lang, const JsonDocument &document, uint32_t expected_revision);

};
extern SysSpecials sysSpecials;
