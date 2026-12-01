"""只读校验三类自包含指令库：元数据、公共属性、特殊链条(schema 3)及纺织机权重。"""
from pathlib import Path
import argparse
import json
import re
import uuid

ROOT = Path(__file__).resolve().parents[2]
MAX_CHAINS = 32
MAX_CHAIN_STEPS = 64


def identity(value):
    parsed = uuid.UUID(value)
    assert parsed.int and str(parsed) == value
    return value


def validate_content_item(item):
    key = identity(item["id"])
    assert isinstance(item["text"], str) and item["text"]
    assert len(item["text"].encode("utf-8")) <= 1024
    if "title" in item:
        assert isinstance(item["title"], str) and not any(ord(c) < 32 or ord(c) == 127 for c in item["title"])
        assert len(item["title"].encode("utf-8")) <= 64
    if "color" in item:
        assert re.fullmatch(r"#[0-9A-Fa-f]{6}", item["color"])
    assert item.get("audio", "default") in {"default", "heads", "tails", "Ahab", "procedure", "final"}
    for flag in ("apply_target", "alert"):
        assert flag not in item or type(item[flag]) is bool
    return key


def contents_v2(doc, lang, kind):
    assert doc["schema_version"] == 2 and doc["lang"] == lang and doc["kind"] == kind
    identity(doc["library_id"])
    assert type(doc["revision"]) is int and 0 <= doc["revision"] <= 0xFFFFFFFF
    assert not ({"items", "ordinary", "references"} & doc.keys())
    ids = set()
    for item in doc["contents"]:
        key = validate_content_item(item)
        assert key not in ids
        ids.add(key)
    return ids


def special_chains_v3(doc, lang):
    assert doc["schema_version"] == 3 and doc["lang"] == lang and doc["kind"] == "special"
    identity(doc["library_id"])
    assert type(doc["revision"]) is int and 0 <= doc["revision"] <= 0xFFFFFFFF
    assert not ({"contents", "pure_specials", "character_chains", "items", "references"} & doc.keys())
    chains = doc["chains"]
    assert isinstance(chains, list) and len(chains) <= MAX_CHAINS
    chain_ids, codes, step_ids = set(), set(), set()
    for chain in chains:
        cid = identity(chain["id"])
        assert cid not in chain_ids
        chain_ids.add(cid)
        assert isinstance(chain["name"], str) and 1 <= len(chain["name"].encode("utf-8")) <= 64
        assert not any(ord(c) < 32 or ord(c) == 127 for c in chain["name"])
        code = chain.get("code", "")
        assert isinstance(code, str) and len(code.encode("utf-8")) <= 32
        assert not any(ord(c) < 32 or ord(c) == 127 for c in code)
        if code:
            assert code not in codes
            codes.add(code)
        assert type(chain["first_bp"]) is int and 0 <= chain["first_bp"] <= 10000
        assert type(chain["increment_bp"]) is int and 0 <= chain["increment_bp"] <= 10000
        assert "enabled" not in chain or type(chain["enabled"]) is bool
        steps = chain["steps"]
        assert isinstance(steps, list) and len(steps) <= MAX_CHAIN_STEPS
        local_steps = set()
        for step in steps:
            sid = validate_content_item(step)
            assert sid not in local_steps
            local_steps.add(sid)
            step_ids.add(sid)
    return chain_ids, step_ids


def check(root):
    shipped_ids, library_ids = set(), set()
    for lang in ("ZH", "EN"):
        folder = lang.lower()
        paths = {
            "ordinary": f"prescript/common/text/{folder}/prescripts.json",
            "special": f"prescript/special/text/{folder}/specials.json",
            "oracle": f"loom/text/{folder}/oracle.json",
        }
        docs, pools = {}, {}
        for kind, relative in paths.items():
            doc = json.loads((root / "fat_data/Resources" / relative).read_text(encoding="utf-8-sig"))
            assert doc["library_id"] not in library_ids
            library_ids.add(doc["library_id"])
            if kind == "special":
                chain_ids, step_ids = special_chains_v3(doc, lang)
                ids = chain_ids | step_ids
                docs[kind] = doc
                pools[kind] = step_ids
                pools["special_chains"] = chain_ids
            else:
                ids = contents_v2(doc, lang, kind)
                docs[kind], pools[kind] = doc, ids
            # 仓库默认库的内容与链条身份互不重复；运行时只做本库查找，不建立全局引用。
            assert not shipped_ids & ids
            shipped_ids.update(ids)

        entries, weights = set(), {}
        for entry in docs["oracle"]["entries"]:
            assert entry["content_id"] in pools["oracle"] and "legacy_id" not in entry
            assert isinstance(entry["type"], str) and entry["type"]
            key = entry["type"], entry["content_id"]
            assert key not in entries
            entries.add(key)
            assert type(entry["weight"]) is int and 1 <= entry["weight"] <= 0x7FFFFFFF
            weights[entry["type"]] = weights.get(entry["type"], 0) + entry["weight"]
        assert all(total <= 0x7FFFFFFF for total in weights.values())
        print(
            f"{lang}: 普通{len(pools['ordinary'])}条，特殊{len(pools['special_chains'])}条链/{len(pools['special'])}步，"
            f"纺织机{len(pools['oracle'])}条；独立库/schema 3 链条/概率权重校验通过"
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=ROOT)
    check(parser.parse_args().root)
