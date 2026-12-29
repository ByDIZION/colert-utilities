#!/usr/bin/env python3
"""Собирает index.json из файлов utilities/*/main.cpp. На GitHub запускается сам, вручную: python tools/build_index.py"""
import hashlib
import json
import pathlib
import re
import sys
import tomllib

KIND = "utility"  # этот репозиторий принимает только такие
ROOT = pathlib.Path(__file__).resolve().parent.parent
FOLDER = ROOT / "utilities"
REQUIRED = ["id", "name", "version", "kind", "summary", "author", "license"]
OPTIONAL = {"description": "", "homepage": "", "tags": [], "libs": [], "icon": "", "photos": [], "changes": ""}


def photo(path):
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*\.(png|jpg|jpeg)", path.name):
        raise ValueError(f"снимок {path.name}: нужен png или jpg, имя латиницей без пробелов")
    raw = path.read_bytes()
    if len(raw) > 8 << 20:
        raise ValueError(f"снимок {path.name} больше 8 МБ")
    return {"file": path.name, "sha256": hashlib.sha256(raw).hexdigest()}


def image(url):
    """Прямой адрес картинки. Те же правила, что в приложении: только GitHub и Imgur."""
    page = re.fullmatch(r"https://(?:www\.)?github\.com/([^/]+)/([^/]+)/(?:blob|raw)/(.+)", url)
    if page:
        url = "https://raw.githubusercontent.com/" + "/".join(page.groups())
    page = re.fullmatch(r"https://(?:www\.)?imgur\.com/(\w+)", url)
    if page:
        url = f"https://i.imgur.com/{page[1]}.png"
    hosts = r"i\.imgur\.com|raw\.githubusercontent\.com|user-images\.githubusercontent\.com|github\.com/user-attachments/assets"
    if not re.fullmatch(rf"https://(?:{hosts})/[\w./%~-]+", url):
        raise ValueError(f"картинка {url}: нужна прямая ссылка на GitHub или Imgur")
    return url


def read(path):
    raw = path.read_bytes()
    text = raw.decode("utf-8-sig")
    passport = re.match(r"\s*/\*colert(.*?)\*/", text, re.S)
    if not passport:
        raise ValueError("в начале нет паспорта /*colert ... */")
    data = tomllib.loads(passport.group(1).replace("\r\n", "\n"))
    missing = [k for k in REQUIRED if not data.get(k)]
    extra = [k for k in data if k not in REQUIRED and k not in OPTIONAL]
    if missing or extra:
        raise ValueError(f"не хватает полей: {missing}, лишние поля: {extra}")
    if data["id"] != path.parent.name:
        raise ValueError(f"папка должна называться {data['id']}")
    if data["kind"] != KIND:
        raise ValueError(f"здесь может лежать только kind = \"{KIND}\"")
    if "ColertStart" not in text or "ColertStop" not in text:
        raise ValueError("нет функций ColertStart и ColertStop")
    data["version"] += ".0" * (2 - data["version"].count("."))
    if not re.fullmatch(r"\d+\.\d+\.\d+(-[0-9A-Za-z.-]+)?", data["version"]):
        raise ValueError("version должна быть вида 1.0.0")
    data = {**OPTIONAL, **data}
    del data["libs"]
    data["description"] = data["description"].strip()
    data["changes"] = data["changes"].strip()
    latest = data["changes"].split(None, 1)[:1]
    if latest != [data["version"]]:
        raise ValueError(f"допишите в начало поля changes, что нового в версии {data['version']}")
    data["sha256"] = hashlib.sha256(raw).hexdigest()
    # Файлы рядом с кодом важнее ссылок: для них известен хеш, и подменить их нельзя.
    data["icon_url"] = image(data["icon"]) if data["icon"] else ""
    data["icon"] = (path.parent / "icon.png").exists()
    links = [{"url": image(url)} for url in data["photos"]]
    data["photos"] = [photo(p) for p in sorted((path.parent / "photos").glob("*"))] or links
    return data


items, failed = [], False
for path in sorted(FOLDER.glob("*/main.cpp")):
    try:
        items.append(read(path))
    except ValueError as error:  # сюда входят ошибки TOML и кодировки
        print(f"{path.parent.name}: {error}", file=sys.stderr)
        failed = True
if failed:
    sys.exit("Каталог не обновлён: исправьте ошибки выше")
text = json.dumps({"format": 2, "items": items}, ensure_ascii=False, indent=2) + "\n"
(ROOT / "index.json").write_text(text, encoding="utf-8", newline="\n")
print(f"В каталоге: {len(items)}")
