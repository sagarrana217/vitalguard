# Demo video tooling

The demo video is rendered from a real run on the QNX 8.0 target, not a screen recording:

1. `tts.ps1` makes one narration clip per scene from `scenes.json` (Windows text-to-speech).
2. `make_target_script.py` turns the scenes into `vgdemo.sh`, which runs on the target under
   `on -p 45`. It drives the pump with `vgctl` and samples `/dev/vitalguard/status` 5 times a second.
3. `render.py` draws the dashboard, console and subtitles from that capture and muxes the audio
   with ffmpeg into `build/vitalguard_demo.mp4`.

Run the laptop on mains power: on battery, Windows throttles timers and the VM's timing gets
about 10x noisier.
