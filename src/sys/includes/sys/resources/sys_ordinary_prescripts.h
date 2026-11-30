/* 【模块职责】FAT普通指令库，库内每条内容都是普通候选；与其它库没有跨库引用。 */
#pragma once
#include "sys/resources/sys_prescript.h"
namespace SysOrdinaryPrescripts {
    /** FAT挂载后加载双语；目标缺失时优先迁移旧集中JSON，再迁移旧TXT，原件保留。 */
    void Load();
    bool Ready(SystemLang_t lang);
    PrescriptId LibraryId(SystemLang_t lang);
    uint32_t Revision(SystemLang_t lang);
    const PrescriptContent *Find(SystemLang_t lang, const PrescriptId &id);
    size_t Count(SystemLang_t lang);
    const PrescriptContent *At(SystemLang_t lang, size_t index);
    bool Draw(SystemLang_t lang, PrescriptContent &out);
    /** 导出完整 schema 2 普通库 JSON 文档（不含运行时状态）。 */
    SysOpResult ExportLibrary(SystemLang_t lang, JsonDocument &out);
    /** 主循环编辑；保存失败回滚内存，不依赖特殊库/纺织机的可用性。 */
    SysOpResult Add(SystemLang_t lang, const String &text);
    /** 完整公共属性新增：item.id 为空时自动生成 UUIDv4，同库重复 UUID 返回 ALREADY_EXISTS。 */
    SysOpResult AddContent(SystemLang_t lang, const PrescriptContent &item, bool check_revision = false,
                           uint32_t expected_revision = 0, PrescriptContent *out_saved = nullptr);
    SysOpResult Update(SystemLang_t lang, const PrescriptContent &content);
    SysOpResult UpdateContent(SystemLang_t lang, const PrescriptContent &content, bool check_revision = false,
                              uint32_t expected_revision = 0);
    SysOpResult Delete(SystemLang_t lang, const PrescriptId &id);
    SysOpResult DeleteContent(SystemLang_t lang, const PrescriptId &id, bool check_revision = false,
                              uint32_t expected_revision = 0);
    /** 同库UUID、语言和expected_revision校验后整体替换；新版本须为expected+1，失败不发布。 */
    SysOpResult ReplaceLibrary(SystemLang_t lang, const JsonDocument &document, uint32_t expected_revision);
}
