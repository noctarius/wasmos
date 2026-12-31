#ifndef WASMOS_LIBUI_ICONS_H
#define WASMOS_LIBUI_ICONS_H

/* libui_icons.h - the built-in icon set: Lucide icons (https://lucide.dev, ISC
 * licence), each named by its codepoint in the icon font the font service
 * loads as FONT_ID_ICONS (/wasmos/system/fonts/icons.ttf). Pass one to
 * ui_draw_icon().
 *
 * This header is also the list of icons that font contains:
 * scripts/fetch_fonts.py reads every UI_ICON_* definition below, checks its
 * codepoint against the pinned Lucide release (scripts/buildgen/font_sources.py)
 * and subsets the font to exactly these glyphs. Adding an icon is one line in
 * the form below, with Lucide's name for it in the trailing comment; an icon
 * not listed here has no glyph in the font. The codepoints are Lucide's own,
 * in the Unicode Private Use Area. */

#define UI_ICON_NONE 0x0000u

/* Files and folders. */
#define UI_ICON_FOLDER 0xE0D7u       /* lucide: folder */
#define UI_ICON_FOLDER_OPEN 0xE247u  /* lucide: folder-open */
#define UI_ICON_FILE 0xE0C0u         /* lucide: file */
#define UI_ICON_FILE_TEXT 0xE0CCu    /* lucide: file-text */
#define UI_ICON_FILE_CODE 0xE0C3u    /* lucide: file-code */
#define UI_ICON_FILE_IMAGE 0xE31Cu   /* lucide: file-image */
#define UI_ICON_FILE_ARCHIVE 0xE30Du /* lucide: file-archive */
#define UI_ICON_PACKAGE 0xE129u      /* lucide: package */

/* Places. */
#define UI_ICON_HARD_DRIVE 0xE0EDu /* lucide: hard-drive */
#define UI_ICON_HOUSE 0xE0F5u      /* lucide: house */
#define UI_ICON_MONITOR 0xE11Du    /* lucide: monitor */

/* Navigation and actions. */
#define UI_ICON_ARROW_UP 0xE04Au      /* lucide: arrow-up */
#define UI_ICON_ARROW_LEFT 0xE048u    /* lucide: arrow-left */
#define UI_ICON_ARROW_RIGHT 0xE049u   /* lucide: arrow-right */
#define UI_ICON_REFRESH 0xE145u       /* lucide: refresh-cw */
#define UI_ICON_CHEVRON_RIGHT 0xE06Fu /* lucide: chevron-right */
#define UI_ICON_CHEVRON_DOWN 0xE06Du  /* lucide: chevron-down */
#define UI_ICON_SEARCH 0xE151u        /* lucide: search */
#define UI_ICON_SETTINGS 0xE154u      /* lucide: settings */
#define UI_ICON_APP_WINDOW 0xE426u    /* lucide: app-window */

/* Media. */
#define UI_ICON_PLAY 0xE13Cu         /* lucide: play */
#define UI_ICON_PAUSE 0xE12Eu        /* lucide: pause */
#define UI_ICON_STOP 0xE167u         /* lucide: square */
#define UI_ICON_SKIP_BACK 0xE15Fu    /* lucide: skip-back */
#define UI_ICON_SKIP_FORWARD 0xE160u /* lucide: skip-forward */
#define UI_ICON_VOLUME 0xE1ABu       /* lucide: volume-2 */
#define UI_ICON_VOLUME_MUTE 0xE1ACu  /* lucide: volume-x */
#define UI_ICON_FILE_MUSIC 0xE55Eu   /* lucide: file-music */
#define UI_ICON_PLUS 0xE13Du         /* lucide: plus */
#define UI_ICON_TRASH 0xE18Eu        /* lucide: trash-2 */

/* Badges (ui_draw_badge, libui_text.h). */
#define UI_ICON_LOCK 0xE10Bu           /* lucide: lock */
#define UI_ICON_LOCK_OPEN 0xE10Cu      /* lucide: lock-open */
#define UI_ICON_SLASH 0xE51Du          /* lucide: slash */
#define UI_ICON_ARROW_UP_RIGHT 0xE04Du /* lucide: arrow-up-right */

#endif /* WASMOS_LIBUI_ICONS_H */
