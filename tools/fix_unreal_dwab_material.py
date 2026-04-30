import unreal


MATERIAL_PATH = "/Game/NewMediaPlayer_Video_Mat.NewMediaPlayer_Video_Mat"
MEDIA_TEXTURE_PATH = "/Game/NewMediaPlayer_Video.NewMediaPlayer_Video"


def obj_path(obj):
    return obj.get_path_name() if obj else "None"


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
        print(f"  Could not set {obj_path(obj)}.{name}: {exc}")
        return False


material = unreal.EditorAssetLibrary.load_asset(MATERIAL_PATH)
media_texture = unreal.EditorAssetLibrary.load_asset(MEDIA_TEXTURE_PATH)

if not material or not media_texture:
    raise RuntimeError(f"Missing material={obj_path(material)} media_texture={obj_path(media_texture)}")

print(f"Fixing material sampler wiring for {obj_path(material)} texture={obj_path(media_texture)}")

changed = 0
expressions = prop(material, "expressions", [])
if hasattr(unreal, "MaterialEditingLibrary"):
    try:
        expressions = unreal.MaterialEditingLibrary.get_all_expressions(material)
    except Exception as exc:
        print(f"  MaterialEditingLibrary.get_all_expressions failed: {exc}")
print(f"  Found {len(expressions)} material expressions")
for expr in expressions:
    texture = prop(expr, "texture")
    class_name = expr.get_class().get_name()
    print(f"  Saw expression {obj_path(expr)} class={class_name} texture={obj_path(texture)} sampler={prop(expr, 'sampler_type', '<missing>')}")
    if texture == media_texture or "TextureSample" in class_name:
        before = prop(expr, "sampler_type", "<missing>")
        ok = set_prop(expr, "sampler_type", unreal.MaterialSamplerType.SAMPLERTYPE_COLOR)
        after = prop(expr, "sampler_type", "<missing>")
        print(f"  Expression {obj_path(expr)} class={expr.get_class().get_name()} texture={obj_path(texture)} sampler {before} -> {after}")
        if ok:
            changed += 1

if hasattr(unreal, "MaterialEditingLibrary"):
    unreal.MaterialEditingLibrary.recompile_material(material)

unreal.EditorAssetLibrary.save_loaded_asset(material)
print(f"Material sampler fix complete changed={changed}")
