"""Small JSON-backed localization layer for the GTK4 editor and quick menu.

Language selection order:
1. ``TOUCH2KEY_LANG`` environment override (e.g. ``en_US`` or ``auto``).
2. Saved manual preference in ``$XDG_CONFIG_HOME/touch2key/settings.json``.
3. System locale (``LC_ALL`` / ``LC_MESSAGES`` / ``LANGUAGE`` / ``LANG``).
4. Simplified Chinese fallback.
"""
from __future__ import annotations

import json
import os
from pathlib import Path

LANG_DIRS = (
    Path(__file__).resolve().parent.parent / "lang",
    Path(__file__).resolve().parent / "lang",
)

LANGUAGE_NAMES = {
    "zh_CN": "简体中文",
    "zh_TW": "繁體中文",
    "en_US": "English",
    "ja_JP": "日本語",
    "ko_KR": "한국어",
    "fr_FR": "Français",
    "de_DE": "Deutsch",
    "es_ES": "Español",
    "ru_RU": "Русский",
}

ALIASES = {
    "zh": "zh_CN",
    "zh_cn": "zh_CN",
    "zh_hans": "zh_CN",
    "zh_sg": "zh_CN",
    "zh_tw": "zh_TW",
    "zh_hant": "zh_TW",
    "zh_hk": "zh_TW",
    "en": "en_US",
    "ja": "ja_JP",
    "ko": "ko_KR",
    "fr": "fr_FR",
    "de": "de_DE",
    "es": "es_ES",
    "ru": "ru_RU",
}

_current = "zh_CN"
_translations: dict[str, str] = {}
_refreshers: list = []


def _locale_dir() -> Path | None:
    for path in LANG_DIRS:
        if path.is_dir():
            return path
    return None


def available_locales() -> list[str]:
    folder = _locale_dir()
    if folder is None:
        return ["zh_CN"]
    found = {p.stem for p in folder.glob("*.json") if p.is_file()}
    found.add("zh_CN")
    order = list(LANGUAGE_NAMES)
    return sorted(found, key=lambda code: (order.index(code) if code in order else 999, code))


def _normalize_locale(value: str | None) -> str | None:
    if not value:
        return None
    token = value.strip().replace("-", "_")
    token = token.split("@", 1)[0].split(".", 1)[0]
    if not token or token in ("C", "POSIX"):
        return None
    low = token.lower()
    if low in ALIASES:
        return ALIASES[low]
    parts = token.split("_")
    candidates = [token]
    if len(parts) >= 2:
        candidates.append(f"{parts[0].lower()}_{parts[1].upper()}")
    candidates.append(parts[0].lower())
    locales = available_locales()
    for cand in candidates:
        if cand in locales:
            return cand
    prefix = parts[0].lower()
    for loc in locales:
        if loc.split("_", 1)[0].lower() == prefix:
            return loc
    return None


def settings_path() -> Path:
    base = os.environ.get("XDG_CONFIG_HOME")
    if base and os.path.isabs(base):
        folder = Path(base) / "touch2key"
    else:
        home = os.environ.get("HOME") or str(Path.home())
        folder = Path(home) / ".config" / "touch2key"
    return folder / "settings.json"


def get_language_preference() -> str:
    """Return 'auto' or a validated locale code from settings.json."""
    path = settings_path()
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError, TypeError):
        return "auto"
    if not isinstance(data, dict):
        return "auto"
    value = data.get("language")
    if isinstance(value, str) and value != "auto":
        loc = _normalize_locale(value)
        if loc:
            return loc
    return "auto"


def save_language_preference(value: str) -> str:
    """Persist 'auto' or a locale code, preserving other settings keys."""
    if value == "auto":
        chosen = "auto"
    else:
        chosen = _normalize_locale(value)
        if chosen is None:
            raise ValueError(f"unsupported language: {value}")
    path = settings_path()
    data: dict = {}
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(raw, dict):
            data = raw
    except (OSError, ValueError, TypeError):
        data = {}
    data["language"] = chosen
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    tmp.replace(path)
    return chosen


def _system_locale() -> str | None:
    for var in ("LC_ALL", "LC_MESSAGES", "LANG"):
        loc = _normalize_locale(os.environ.get(var))
        if loc:
            return loc
    language = os.environ.get("LANGUAGE", "")
    for item in language.split(":"):
        loc = _normalize_locale(item)
        if loc:
            return loc
    return None


def detect_locale() -> str:
    """Return the locale derived from the environment, or zh_CN fallback."""
    return _system_locale() or "zh_CN"


def resolve_locale() -> str:
    override = os.environ.get("TOUCH2KEY_LANG", "").strip()
    if override:
        if override.lower() == "auto":
            pref = get_language_preference()
            if pref != "auto":
                return pref
            return _system_locale() or "zh_CN"
        loc = _normalize_locale(override)
        if loc:
            return loc
    pref = get_language_preference()
    if pref != "auto":
        return pref
    return _system_locale() or "zh_CN"


def _load_locale(locale: str | None = None) -> tuple[str, dict[str, str]]:
    if locale is None:
        wanted = resolve_locale()
    else:
        wanted = _normalize_locale(locale) or "zh_CN"
    folder = _locale_dir()
    if folder is not None:
        path = folder / f"{wanted}.json"
        if path.is_file() and wanted != "zh_CN":
            try:
                data = json.loads(path.read_text(encoding="utf-8"))
                table = data.get("translations", {})
                if isinstance(table, dict):
                    return wanted, {str(k): str(v) for k, v in table.items()
                                    if isinstance(k, str) and isinstance(v, str)}
            except (OSError, ValueError, TypeError):
                pass
    return "zh_CN", {}


def add_language_listener(callback) -> None:
    """Register a callback that refreshes cached translations in a UI module."""
    if callback not in _refreshers:
        _refreshers.append(callback)


def set_language(locale: str | None = None) -> str:
    global _current, _translations
    _current, _translations = _load_locale(locale)
    for callback in list(_refreshers):
        callback()
    return _current


def get_language() -> str:
    return _current


def tr(text: str) -> str:
    if not isinstance(text, str):
        return text
    return _translations.get(text, text)


def trf(template: str, *args) -> str:
    translated = tr(template)
    try:
        return translated.format(*args)
    except (IndexError, KeyError, ValueError):
        try:
            return template.format(*args)
        except (IndexError, KeyError, ValueError):
            return template


set_language()
