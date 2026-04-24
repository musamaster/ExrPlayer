# EXR Player

Minimal desktop EXR sequence player prototype with:

- Folder picker
- Play / pause
- Timeline slider
- FPS presets
- OpenGL-backed display
- Background EXR loading with eager texture upload

## Install

```powershell
python -m pip install -r requirements.txt
```

## Run

```powershell
python main.py
```

## Notes

- This prototype eagerly decodes every `.exr` in the selected folder and uploads each frame as an OpenGL texture.
- That makes playback simple and responsive, but large sequences may exceed system RAM or GPU VRAM.
- The loader currently expects standard `R`, `G`, `B` channels and optional `A`.
- Pixel values are uploaded as float textures and tone-mapped in the shader for display.

## Next Steps

- Stream frames with an LRU texture cache instead of preloading the entire sequence.
- Move EXR decode to a native extension for speed.
- Add CUDA decode / processing path for DWA blocks.
