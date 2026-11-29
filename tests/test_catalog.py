import re
from pathlib import Path

from modlist_optimizer import catalog, inifile

ROOT = Path(__file__).resolve().parents[1]


def test_every_idea_documented():
    text = (ROOT / "docs" / "ideas.md").read_text(encoding="utf-8")
    anchors = set(re.findall(r'<a id="([a-z0-9-]+)"></a>', text))
    missing = [i.id for i in catalog.IDEAS if i.id not in anchors]
    assert not missing, missing
    assert not anchors - set(catalog.BY_ID), anchors - set(catalog.BY_ID)


def test_plugin_keys_match_shipped_inis():
    for name, plugin in catalog.PLUGINS.items():
        shipped = inifile.read(ROOT / "plugins" / name / plugin.ini)
        shipped_keys = {(s, k) for s, keys in shipped.items() for k in keys}
        ours = {(k.section.lower(), k.key.lower()) for k in plugin.keys}
        assert ours == shipped_keys, (name, ours ^ shipped_keys)


def test_idea_keys_exist():
    for idea in catalog.IDEAS:
        if idea.plugin:
            names = {f"{k.section}.{k.key}" for k in catalog.PLUGINS[idea.plugin].keys}
            assert set(idea.on) <= names, idea.id


def test_plugin_sources_read_every_key():
    for name, plugin in catalog.PLUGINS.items():
        src = "\n".join(p.read_text(encoding="utf-8") for p in (ROOT / "plugins" / name).glob("*.cpp"))
        for k in plugin.keys:
            assert f'"{k.key}"' in src, (name, k.key)
