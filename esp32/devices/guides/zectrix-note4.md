# ZecTrix NOTE4

A 4.2-inch 400x300 4-grayscale and monochrome e-paper desk companion and offline book reader with a microphone, speech-boosted speaker, hardware RTC, two-way NFC tag, battery, and three physical buttons (no touchscreen). Supports landscape (400x300) and vertical (300x400) orientations.

## Controls

- Front `OK`: single-press (`1x OK`) in Muse mode switches `FACE` and `TEXT` layouts (or toggles a `- [ ]` task in Desk Memo, dismisses a full-screen card, or wakes from Standby); double-press (`2x OK`) switches Muse mode and eBook Reader mode; hold (`Hold OK`) talks to Muse in Muse mode or eBook Reader mode (attaching the open book page).
- Side `UP / DOWN`: follow screen orientation (Left / Right in 90 or 270 deg). Adjust volume in `FACE` mode, scroll pages in `TEXT` history, Markdown cards, and `eBook` mode, and step through menus or checklists.
- Hold `UP + OK` (0.5 s): open or close the Unified Menu (mode switch, mute, volume, Speaker Voice Boost, layout, Save Reply to Books, Desk Memo, Standby Clock, Timezone, Pomodoro, Power Off).
- Hold `UP + DOWN` (0.7 s): reboot the device.

## Rich Markdown, 4-Gray Images, eBook Q&A & Checklist

- Call `display.show_markdown` (`markdown`, optional `title`, optional `save_memo`) to render full-screen Montserrat headings, `**bold**`, inline `code`, code blocks, `- [ ]` tasks, bullets, and `| pipe |` tables with `UP / DOWN` paging. Prefer it over images for text, tables, and plans.
- Call `ebook.get_current_page` for the open book title, chapter, page, and excerpt, and `ebook.save_note` (`title`, `markdown`, optional `open_now`) to save Markdown notes or guides into `/files/books/` for offline reading.
- Call `memo.get` or `memo.update` (`markdown`, optional `append`, optional `show`) to read or update the Desk Sticky Memo and Standby Clock `- [ ]` checklist.
- Use `display.show_image`, `display.draw_file`, or `display.draw_url` (baseline JPEG under 30 KB) for 4-grayscale pictures or diagrams, and `device.set_mode` (`ebook` or `muse`) to switch modes.
