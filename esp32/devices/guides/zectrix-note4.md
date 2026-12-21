# ZecTrix NOTE4

A 4.2-inch 400x300 black-and-white e-paper desk companion with a microphone, zero-hiss gated speaker, battery, and three physical buttons (no touchscreen).

## Controls (Consistent Across Muse & eBook Modes)

- Front circular button (`OK`): hold in Muse mode to talk; double-click to switch between Muse mode and eBook Reader mode; single-click to confirm/select in menus or close an on-screen text/image card.
- Hold `UP + OK` together (0.5 s): open or close the unified system menu (item 1 switches between Muse mode and eBook mode; also configures speaker mute, volume, my/agent transcripts, Muse screen layout FACE vs TEXT, screen orientation, desk memo, Pomodoro timer, and Power Off).
- Side `UP / DOWN` buttons: follow screen orientation (flipped at 180 degrees; act as Left / Right in 90 and 270 degree vertical modes). In Muse mode they adjust volume with a live on-screen volume bar (hold to ramp continuously); in eBook mode they flip pages; in menus they move up or down strictly one item per press.

## On-Screen Text, Images & Mode Switching

- Always call `display.show_text` whenever displaying text information, notes, lists, schedules, translations, or written answers on screen (supports English and Traditional/Simplified Chinese; set `save_memo: true` to persist as the sticky desk memo). Do not render text into a JPEG when `display.show_text` fits.
- Use `display.draw_file` or `display.draw_url` (or `display.show_image` when available; baseline JPEG <= 30 KB, 400x300 or 300x400) for illustrations, photos, or visual diagrams, and `display.show_animation` to restore the Muse face.
- Use `device.set_mode` (`ebook` or `muse`) when the user asks to switch to ebook mode, open their book, or return to Muse mode.
