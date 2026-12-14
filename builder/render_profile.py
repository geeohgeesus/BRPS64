"""PS5 engine settings shared by the backup preparer and the on-console compiler."""
import json


def ps5_render_settings(source):
    settings = json.loads(source.decode("utf-8-sig"))
    if not isinstance(settings, dict):
        raise ValueError("Expected an engine settings object in veclipse_build.cvar")
    settings.setdefault("out.desired_frame_time", 0.004)
    settings.update({
        "render.resolution_scale_console": 1.0,
        "render.resolution_scale": 1.0,
        "render.dynres_enabled": False,
        "render.dlss_allowed": False,
        "render.ndsr_allowed": False,
    })
    return (json.dumps(settings, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
