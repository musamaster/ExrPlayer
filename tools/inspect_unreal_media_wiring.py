import unreal


def obj_path(obj):
    return obj.get_path_name() if obj else "None"


def prop(obj, name, default=None):
    try:
        return obj.get_editor_property(name)
    except Exception:
        return default


def describe_media_section(section):
    print(f"SECTION {obj_path(section)} class={section.get_class().get_name()}")
    for name in [
        "media_source",
        "media_texture",
        "media_sound_component",
        "b_use_external_media_player",
        "use_external_media_player",
        "external_media_player",
        "media_source_proxy_index",
        "texture_index",
        "b_looping",
        "start_frame_offset",
    ]:
        value = prop(section, name, "<missing>")
        if hasattr(value, "get_path_name"):
            value = obj_path(value)
        print(f"  {name}: {value}")


def inspect_level_sequence(asset_path):
    seq = unreal.EditorAssetLibrary.load_asset(asset_path)
    if not seq:
        return
    print(f"LEVEL_SEQUENCE {asset_path}")
    tracks = []
    if hasattr(seq, "get_tracks"):
        tracks.extend(seq.get_tracks())
    if hasattr(seq, "get_master_tracks"):
        tracks.extend(seq.get_master_tracks())
    movie_scene = seq.get_movie_scene()
    if movie_scene and hasattr(movie_scene, "get_master_tracks"):
        tracks.extend(movie_scene.get_master_tracks())
    if movie_scene and hasattr(movie_scene, "get_bindings"):
        for binding in movie_scene.get_bindings():
            tracks.extend(binding.get_tracks())
    if hasattr(seq, "get_bindings"):
        for binding in seq.get_bindings():
            tracks.extend(binding.get_tracks())
    if not tracks:
        print("  No tracks found through Python API")
        print(f"  LevelSequence methods: {[name for name in dir(seq) if 'track' in name.lower() or 'binding' in name.lower()]}")
        if movie_scene:
            print(f"  MovieScene methods: {[name for name in dir(movie_scene) if 'track' in name.lower() or 'binding' in name.lower()]}")
    for track in tracks:
        print(f" TRACK {obj_path(track)} class={track.get_class().get_name()}")
        for section in track.get_sections():
            if "Media" in section.get_class().get_name():
                describe_media_section(section)


def inspect_media_assets():
    for asset_path in unreal.EditorAssetLibrary.list_assets("/Game", recursive=True, include_folder=False):
        data = unreal.EditorAssetLibrary.find_asset_data(asset_path)
        class_name = str(data.asset_class_path.asset_name)
        if class_name in ("MediaPlayer", "MediaTexture", "DwabMediaSource", "ImgMediaSource", "FileMediaSource"):
            asset = unreal.EditorAssetLibrary.load_asset(asset_path)
            print(f"ASSET {asset_path} class={class_name}")
            if class_name == "MediaTexture":
                print(f"  media_player: {obj_path(prop(asset, 'media_player'))}")
            if class_name == "MediaPlayer":
                print(f"  play_on_open: {prop(asset, 'play_on_open')}")
                print(f"  desired_player_name: {prop(asset, 'desired_player_name')}")
            if class_name == "DwabMediaSource":
                print(f"  sequence_path: {prop(asset, 'sequence_path')}")


for asset_path in unreal.EditorAssetLibrary.list_assets("/Game", recursive=True, include_folder=False):
    data = unreal.EditorAssetLibrary.find_asset_data(asset_path)
    if str(data.asset_class_path.asset_name) == "LevelSequence":
        inspect_level_sequence(asset_path)

inspect_media_assets()
