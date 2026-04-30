import unreal

paths = [
    "/Game/NewMediaPlayer",
    "/Game/NewMediaPlayer_Video",
    "/Game/NewMediaPlayer_Video_Mat",
    "/Game/DwabMedia",
]

for path in paths:
    asset = unreal.load_asset(path)
    unreal.log(f"DWAB_INSPECT asset={path} class={asset.get_class().get_name() if asset else 'None'}")
    if not asset:
        continue
    for prop in [
        "media_player",
        "render_mode",
        "auto_clear",
        "clear_color",
        "new_style_output",
        "enable_gen_mips",
        "address_x",
        "address_y",
    ]:
        try:
            unreal.log(f"DWAB_INSPECT {path}.{prop}={asset.get_editor_property(prop)}")
        except Exception:
            pass
