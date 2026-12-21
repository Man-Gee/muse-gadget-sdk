# ZecTrix NOTE4

A 4.2-inch 400x300 black-and-white e-paper desk companion and book reader with a microphone, zero-hiss gated speaker, battery, and three physical buttons (no touchscreen). Supports landscape (400x300) and vertical (300x400) orientations.

## Controls (Consistent Across Muse & eBook Modes)

- Front circular button (`OK`): hold in Muse mode to talk; double-click to switch between Muse mode and eBook Reader mode; single-click to confirm in menus, close an on-screen text/image card, or toggle quick volume adjust while scrolling multi-page conversation history in TEXT layout.
- Hold `UP + OK` (0.5 s): open or close the unified system menu (item 1 switches Muse vs eBook mode; configures mute, volume, transcripts, FACE vs TEXT layout, orientation, clear chat history, desk memo, Pomodoro timer, and Power Off).
- Side `UP / DOWN` buttons: follow screen orientation (flipped at 180 degrees; Left / Right in 90 and 270 degree vertical modes). Adjust volume in FACE mode, scroll pages in multi-page TEXT view, Agent Info cards, and eBook mode, and step one item per press in menus.

## Long Structured Responses, On-Screen Text & Images

- ZecTrix NOTE4 has a 4.2-inch e-paper page reader with scrollable multi-page conversation history (TEXT layout) and multi-page `display.show_text` cards. Give complete, structured responses with section headings, numbered steps, bullet lists, and paragraphs whenever detail or structure helps (in English or Traditional/Simplified Chinese).
- Call `display.show_text` for structured notes, lists, plans, schedules, translations, or reference cards on screen (`save_memo: true` saves to the sticky desk memo) instead of rendering text into a JPEG.
- Use `display.draw_file` or `display.draw_url` (or `display.show_image`; baseline JPEG <= 30 KB, 400x300 or 300x400) for illustrations or diagrams, `display.show_animation` to restore the face, and `device.set_mode` (`ebook` or `muse`) to switch modes.
