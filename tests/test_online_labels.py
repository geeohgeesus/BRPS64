import copy
import json
import unittest

from builder import online_labels as labels


def entry(key, *translations):
    return {"id": key, "translations": [
        {"language": {"language": language, "country": country}, "text": text, "version": 4}
        for language, country, text in translations]}


def doc(*entries):
    return {"segments": [{"exported_objects": [{"strings": []}, *entries]}]}


class OnlineLabelsTests(unittest.TestCase):
    def setUp(self):
        self.documents = {
            labels.MENUS: doc(entry("CONFIRMATION_MENU_COOP_CHOICE_NORMAL", ("en", "us", "CAMPAIGN")),
                              entry("CONFIRMATION_MENU_COOP_CHOICE_COOP", ("en", "us", "LOCAL CO-OP")),
                              entry("CONFIRMATION_MENU_COOP_GAMESHARE",
                                    ("en", "us", "CO-OP: GAMESHARE"), ("es", "mx", "COOP (GAMESHARE)"),
                                    ("zh", "tw", "合作：遊戲分享"), ("zh", "cn", "合作：游戏分享"))),
            labels.MULTIPLAYER: doc(entry("MAIN_MENU_BATTLE_MODE_GAMESHARE", ("en", "us", "GameShare")),
                                    entry("MULTIPLAYER_MENU_GAMESHARE_OPTION_ONLINE",
                                          ("zh", "cn", "线上游玩"), ("es", "mx", "En línea"),
                                          ("zh", "tw", "線上"), ("en", "us", "Online")))
        }

    def test_only_third_label_changes(self):
        expected = copy.deepcopy(self.documents)
        third = expected[labels.MENUS]["segments"][0]["exported_objects"][3]
        for tr, text in zip(third["translations"], ("ONLINE", "EN LÍNEA", "線上", "线上游玩")):
            tr["text"] = text
        edited = labels.build_edits(self.documents)
        self.assertEqual(set(edited), {labels.MENUS})
        self.assertEqual(json.loads(edited[labels.MENUS]), expected[labels.MENUS])
        self.assertEqual(self.documents, expected)

    def test_missing_locale_is_not_replaced_with_another_country(self):
        self.documents[labels.MULTIPLAYER]["segments"][0]["exported_objects"][2]["translations"].pop()
        with self.assertRaisesRegex(ValueError, "locales"):
            labels.build_edits(self.documents)
