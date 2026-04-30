import unreal


SEQUENCE_PATH = "/Game/LS_TestDwab.LS_TestDwab"
DWAB_SOURCE_PATH = "/Game/DwabMedia.DwabMedia"
MEDIA_PLAYER_PATH = "/Game/NewMediaPlayer.NewMediaPlayer"
MEDIA_TEXTURE_PATH = "/Game/NewMediaPlayer_Video.NewMediaPlayer_Video"


def prop(obj, name, default=None):
    try:
        return obj.get_editor_property(name)
    except Exception:
        return default


def set_prop(obj, name, value):
    try:
        obj.set_editor_property(name, value)
        return True
    except Exception as exc:
        print(f"  Could not set {name}: {exc}")
        return False


def obj_path(obj):
    return obj.get_path_name() if obj else "None"


seq = unreal.EditorAssetLibrary.load_asset(SEQUENCE_PATH)
dwab_source = unreal.EditorAssetLibrary.load_asset(DWAB_SOURCE_PATH)
media_player = unreal.EditorAssetLibrary.load_asset(MEDIA_PLAYER_PATH)
media_texture = unreal.EditorAssetLibrary.load_asset(MEDIA_TEXTURE_PATH)

if not seq or not dwab_source or not media_player or not media_texture:
    raise RuntimeError(
        f"Missing required asset seq={obj_path(seq)} source={obj_path(dwab_source)} "
        f"player={obj_path(media_player)} texture={obj_path(media_texture)}"
    )

print(f"Fixing DWAB media wiring for {SEQUENCE_PATH}")
print(f"  source={obj_path(dwab_source)}")
print(f"  player={obj_path(media_player)}")
print(f"  texture={obj_path(media_texture)}")

removed = 0
kept = 0
tracks = list(seq.get_tracks()) if hasattr(seq, "get_tracks") else []
for track in list(tracks):
    sections = list(track.get_sections())
    media_sections = [section for section in sections if "Media" in section.get_class().get_name()]
    if not media_sections:
        continue

    keep_track = False
    for section in media_sections:
        source = prop(section, "media_source")
        if source == dwab_source:
            keep_track = True
            kept += 1
            print(f"  Keeping DWAB media section {obj_path(section)}")
            set_prop(section, "media_source", dwab_source)
            set_prop(section, "media_texture", media_texture)
            # Use the normal Sequencer media-track path: Sequencer creates/owns
            # the runtime player and assigns it directly to this MediaTexture.
            # The external-player path depends on an editor/player asset being
            # alive, which is exactly what made playback vanish when the Media
            # Player window was closed.
            set_prop(section, "external_media_player", None)
            set_prop(section, "use_external_media_player", False)
        else:
            print(f"  Removing conflicting media track {obj_path(track)} source={obj_path(source)}")

    if not keep_track:
        if seq.remove_track(track):
            removed += 1
        else:
            print(f"  WARNING: remove_track returned false for {obj_path(track)}")

if hasattr(media_texture, "set_default_media_player"):
    media_texture.set_default_media_player(media_player)
if hasattr(media_texture, "set_media_player"):
    media_texture.set_media_player(media_player)
else:
    set_prop(media_texture, "media_player", media_player)
# Keep legacy external-sampler output because the existing material uses a
# MediaTexture/External sampler node. Turning this on makes UE require a Color
# sampler and causes the material to fall back to default in game.
set_prop(media_texture, "new_style_output", False)
set_prop(media_texture, "auto_clear", True)
if hasattr(media_texture, "update_resource"):
    media_texture.update_resource()

unreal.EditorAssetLibrary.save_loaded_asset(seq)
unreal.EditorAssetLibrary.save_loaded_asset(media_texture)
unreal.EditorAssetLibrary.save_loaded_asset(media_player)

print(f"DWAB media wiring fixed: kept={kept} removed_conflicting_tracks={removed}")
