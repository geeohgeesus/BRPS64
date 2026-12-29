"""Rename the third play mode using the game's localized Online label."""
import json

MENUS = "101fd35fb642dfa7"
MULTIPLAYER = "472b0e87817578fb"
ASSETS = (MENUS, MULTIPLAYER)
REVISION = 3


def _translations(document, key):
    objects = document["segments"][0]["exported_objects"]
    row = next(row for row in objects if row.get("id") == key)
    result = {}
    for translation in row["translations"]:
        loc = translation.get("language", {})
        locale = (loc.get("language"), loc.get("country"))
        if locale in result:
            raise ValueError("Duplicate menu locale")
        result[locale] = translation
    return result


def build_edits(documents):
    # Read the localized wording from multiplayer without modifying that menu.
    online = _translations(documents[MULTIPLAYER], "MULTIPLAYER_MENU_GAMESHARE_OPTION_ONLINE")
    third = _translations(documents[MENUS], "CONFIRMATION_MENU_COOP_GAMESHARE")
    if not third or third.keys() != online.keys():
        raise ValueError("Inconsistent multiplayer menu locales")
    for locale, option in third.items():
        text = online[locale]["text"]
        if not text:
            raise ValueError("Empty Online label")
        option["text"] = text.upper() if option["text"].isupper() else text
    return {MENUS: json.dumps(documents[MENUS], separators=(",", ":"), ensure_ascii=False).encode()}
