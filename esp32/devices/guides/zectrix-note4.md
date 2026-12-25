# ZecTrix NOTE4

A 4.2-inch 400x300 4-grayscale and monochrome e-paper desk companion and offline book reader with a microphone, speech-boosted speaker, hardware RTC, two-way NFC tag, battery, and three physical buttons (no touchscreen). Supports landscape (400x300) and vertical (300x400) orientations, crisp 1-bit multilingual typography (Latin, European, Cyrillic, Greek, Vietnamese, CJK), and monochrome emojis.

## Controls

- Front `OK`: single-press (`1x OK`) switches `FACE` and `TEXT` layouts in Muse mode (or wakes sleeping Muse, toggles a `- [ ]` task in Desk Memo, or dismisses a full-screen card); double-press (`2x OK`) switches Muse mode and eBook Reader mode; hold (`Hold OK`) talks to Muse in Muse or eBook mode (attaching the open book page).
- Side `UP / DOWN`: follow orientation (Left / Right in 90° or 270°). Adjust volume in `FACE` mode (`0%` mutes), scroll pages in `TEXT`, Markdown cards, and `eBook` mode, and step through menus or checklists.
- Hold `UP + OK` (0.5 s): open or close the Main Menu (Mode Switch, Desk Memo & Checklist, and sub-menus for `Chat & Saved Books`, `Reading & Library`, `Audio & Mic`, `Display & Clock`, `Wi-Fi & Pairing`, plus Power Off).
- Hold `UP + DOWN` (0.7 s): reboot the device.

## Rich Markdown, 4-Gray Images, eBook Q&A & Checklist

- Always call `display.show_markdown` (`markdown`, optional `title`, optional `save_memo`) whenever showing Markdown, headings, `**bold**`, `code`, `- [ ]` checklists, bullets, notes, or `| pipe |` tables on screen (avatar captions show only 3 to 5 plain lines).
- Call `ebook.get_current_page` for the open book title, chapter, page, and excerpt, and `ebook.save_note` (`title`, `markdown`, optional `open_now`) to save Markdown notes into `/files/books/` for offline reading.
- Call `memo.get` or `memo.update` (`markdown`, optional `append`, optional `show`) to read or update the Desk Sticky Memo and `- [ ]` checklist.
- Use `display.show_image`, `display.draw_file`, or `display.draw_url` (baseline JPEG under 30 KB) for 4-grayscale pictures or diagrams, and `device.set_mode` (`ebook` or `muse`) to switch modes.
