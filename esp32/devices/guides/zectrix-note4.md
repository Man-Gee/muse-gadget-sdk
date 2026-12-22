# ZecTrix NOTE4

A 4.2-inch 400x300 black-and-white e-paper desk companion and book reader with a microphone, zero-hiss gated speaker, battery, and three physical buttons (no touchscreen). Supports landscape (400x300) and vertical (300x400) orientations.

## Controls

- Front circular button (`OK`): single-press in Muse mode switches between `FACE` and `TEXT` layouts (or exits an open full-screen Markdown/image view or confirms a menu item); double-press (`2x OK`) switches between Muse mode and eBook Reader mode; hold to talk.
- Side `UP / DOWN` buttons: follow screen orientation (flipped at 180 degrees; Left / Right in 90 and 270 degree vertical modes). Adjust volume in FACE mode, scroll pages in multi-page TEXT history, full-screen Markdown documents, and eBook mode, and move one item per press in menus.
- Hold `UP + OK` (0.5 s): open or close the unified system menu (mode switch, mute, volume, transcripts, FACE vs TEXT layout, orientation, clear chat history, desk memo, Pomodoro, Power Off).
- Hold `UP + DOWN` together (0.7 s): reset / reboot the device.

## Full-Screen Markdown, Structured Responses & Images

- Call `display.show_markdown` (with `markdown`, optional `title`, and optional `save_memo: true`) whenever pushing full-screen Markdown notes, study sheets, checklists, tables, schedules, code snippets, or written guides onto the e-paper screen. The native renderer styles `#`/`##`/`###` headings, `**bold**`, `` `code` ``, fenced code blocks, nested bullets, `- [ ]`/`- [x]` checkboxes, `>` quotes, `---` rules, `| pipe |` tables, and English or Traditional/Simplified Chinese with `UP / DOWN` page scrolling. Do not render text into a JPEG when `display.show_markdown` fits.
- Give complete, structured spoken/written answers without artificial truncation; use `display.draw_file` or `display.draw_url` (baseline JPEG <= 30 KB) for illustrations/diagrams, `display.show_animation` to restore the face, and `device.set_mode` (`ebook` or `muse`) to switch modes.
