/*
   Panel managing.

   Copyright (C) 1994-2026
   Free Software Foundation, Inc.

   Written by:
   Miguel de Icaza, 1995
   Timur Bakeyev, 1997, 1999
   Slava Zanko <slavazanko@gmail.com>, 2013
   Andrew Borodin <aborodin@vmail.ru>, 2013-2023

   This file is part of the Midnight Commander.

   The Midnight Commander is free software: you can redistribute it
   and/or modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation, either version 3 of the License,
   or (at your option) any later version.

   The Midnight Commander is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/** \file panel.c
 *  \brief Source: panel managin module
 */

#include <config.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>  // UINT_MAX
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <dlfcn.h>

#include "lib/global.h"

#include "lib/tty/tty.h"
#include "lib/tty/mouse.h"  // Gpm_Event
#include <slang.h>
#include <math.h>
#include "lib/tty/key.h"  // XCTRL and ALT macros
#include "lib/skin.h"
#include "lib/strutil.h"
#include "lib/mcconfig.h"
#include "lib/vfs/vfs.h"
#include "lib/unixcompat.h"
#include "lib/search.h"
#include "lib/timefmt.h"  // file_date()
#include "lib/util.h"
#include "lib/widget.h"
#include "lib/widget/dialog-switch.h"
#include "lib/hook.h"
#include "lib/widget/dialog.h"
#include "lib/charsets.h"  // get_codepage_id ()
#include "lib/event.h"

#include "src/setup.h"  // For loading/saving panel options
#include "src/execute.h"
#include "src/selcodepage.h"  // select_charset (), SELECT_CHARSET_NO_TRANSLATE
#include "src/keymap.h"       // global_keymap_t
#include "src/history.h"
#ifdef ENABLE_SUBSHELL
#include "src/subshell/subshell.h"  // subshell_chdir()
#endif

#include "src/usermenu.h"

#include "dir.h"
#include "boxes.h"
#include "tree.h"
#include "ext.h"     // regexp_command
#include "layout.h"  // Most layout variables are here
#include "cmd.h"
#include "command.h"  // the_cmdline
#include "filemanager.h"
#include "mountlist.h"  // my_statfs
#include "cd.h"         // cd_error_message()

#include "panel.h"

/*** global variables ****************************************************************************/

/* The hook list for the select file function */
hook_t *select_file_hook = NULL;

mc_fhl_t *mc_filehighlight = NULL;

/*** file scope macro definitions ****************************************************************/

typedef enum
{
    FATTR_NORMAL = 0,
    FATTR_CURRENT,
    FATTR_MARKED,
    FATTR_MARKED_CURRENT,
    FATTR_STATUS
} file_attr_t;

#define DEFAULT_USER_FORMAT "half type name | size | perm"

/* select/unselect dialog results */
#define SELECT_RESET ((mc_search_t *) (-1))
#define SELECT_ERROR ((mc_search_t *) (-2))

/* mouse position relative to file list */
#define MOUSE_UPPER_FILE_LIST (-1)
#define MOUSE_BELOW_FILE_LIST (-2)
#define MOUSE_AFTER_LAST_FILE (-3)

/*** file scope type declarations ****************************************************************/

typedef enum
{
    MARK_DONT_MOVE = 0,
    MARK_DOWN = 1,
    MARK_FORCE_DOWN = 2,
    MARK_FORCE_UP = 3
} mark_act_t;

/*
 * This describes a format item.  The parse_display_format routine parses
 * the user specified format and creates a linked list of format_item_t structures.
 */
typedef struct format_item_t
{
    int requested_field_len;
    int field_len;
    align_crt_t just_mode;
    gboolean expand;
    const char *(*string_fn) (const file_entry_t *fe, int len);
    char *title;
    const char *id;
} format_item_t;

/* File name scroll states */
typedef enum
{
    FILENAME_NOSCROLL = 1,
    FILENAME_SCROLL_LEFT = 2,
    FILENAME_SCROLL_RIGHT = 4
} filename_scroll_flag_t;

/*** forward declarations (file scope functions) *************************************************/

static const char *string_file_name (const file_entry_t *fe, int len);
static const char *string_file_size (const file_entry_t *fe, int len);
static const char *string_file_size_brief (const file_entry_t *fe, int len);
static const char *string_file_type (const file_entry_t *fe, int len);
static const char *string_file_mtime (const file_entry_t *fe, int len);
static const char *string_file_atime (const file_entry_t *fe, int len);
static const char *string_file_ctime (const file_entry_t *fe, int len);
static const char *string_file_permission (const file_entry_t *fe, int len);
static const char *string_file_perm_octal (const file_entry_t *fe, int len);
static const char *string_file_nlinks (const file_entry_t *fe, int len);
static const char *string_inode (const file_entry_t *fe, int len);
static const char *string_file_nuid (const file_entry_t *fe, int len);
static const char *string_file_ngid (const file_entry_t *fe, int len);
static const char *string_file_owner (const file_entry_t *fe, int len);
static const char *string_file_group (const file_entry_t *fe, int len);
static const char *string_marked (const file_entry_t *fe, int len);
static const char *string_space (const file_entry_t *fe, int len);
static const char *string_dot (const file_entry_t *fe, int len);

/*** file scope variables ************************************************************************/

static panel_field_t panel_fields[] = {
    { "unsorted", 12, TRUE, J_LEFT_FIT,
      // TRANSLATORS: one single character to represent 'unsorted' sort mode
      // TRANSLATORS: no need to translate 'sort', it's just a context prefix
      N_ ("sort|u"), N_ ("&Unsorted"), TRUE, FALSE, string_file_name, (GCompareFunc) unsorted },
    { "name", 12, TRUE, J_LEFT_FIT,
      // TRANSLATORS: one single character to represent 'name' sort mode
      // TRANSLATORS: no need to translate 'sort', it's just a context prefix
      N_ ("sort|n"), N_ ("&Name"), TRUE, TRUE, string_file_name, (GCompareFunc) sort_name },
    { "version", 12, TRUE, J_LEFT_FIT,
      // TRANSLATORS: one single character to represent 'version' sort mode
      // TRANSLATORS: no need to translate 'sort', it's just a context prefix
      N_ ("sort|v"), N_ ("&Version"), TRUE, FALSE, string_file_name, (GCompareFunc) sort_vers },
    { "extension", 12, TRUE, J_LEFT_FIT,
      // TRANSLATORS: one single character to represent 'extension' sort mode
      // TRANSLATORS: no need to translate 'sort', it's just a context prefix
      N_ ("sort|e"), N_ ("E&xtension"), TRUE, FALSE,
      string_file_name,  // TODO: string_file_ext
      (GCompareFunc) sort_ext },
    { "size", 7, FALSE, J_RIGHT,
      // TRANSLATORS: one single character to represent 'size' sort mode
      // TRANSLATORS: no need to translate 'sort', it's just a context prefix
      N_ ("sort|s"), N_ ("&Size"), TRUE, TRUE, string_file_size, (GCompareFunc) sort_size },
    { "bsize", 7, FALSE, J_RIGHT, "", N_ ("Block Size"), FALSE, FALSE, string_file_size_brief,
      (GCompareFunc) sort_size },
    { "type", 1, FALSE, J_LEFT, "", "", FALSE, TRUE, string_file_type, NULL },
    { "mtime", 12, FALSE, J_RIGHT,
      // TRANSLATORS: one single character to represent 'Modify time' sort mode
      // TRANSLATORS: no need to translate 'sort', it's just a context prefix
      N_ ("sort|m"), N_ ("&Modify time"), TRUE, TRUE, string_file_mtime, (GCompareFunc) sort_time },
    { "atime", 12, FALSE, J_RIGHT,
      // TRANSLATORS: one single character to represent 'Access time' sort mode
      // TRANSLATORS: no need to translate 'sort', it's just a context prefix
      N_ ("sort|a"), N_ ("&Access time"), TRUE, TRUE, string_file_atime,
      (GCompareFunc) sort_atime },
    { "ctime", 12, FALSE, J_RIGHT,
      // TRANSLATORS: one single character to represent 'Change time' sort mode
      // TRANSLATORS: no need to translate 'sort', it's just a context prefix
      N_ ("sort|h"), N_ ("C&hange time"), TRUE, TRUE, string_file_ctime,
      (GCompareFunc) sort_ctime },
    { "perm", 10, FALSE, J_LEFT, "", N_ ("Permission"), FALSE, TRUE, string_file_permission, NULL },
    { "mode", 6, FALSE, J_RIGHT, "", N_ ("Perm"), FALSE, TRUE, string_file_perm_octal, NULL },
    { "nlink", 2, FALSE, J_RIGHT, "", N_ ("Nl"), FALSE, TRUE, string_file_nlinks, NULL },
    { "inode", 5, FALSE, J_RIGHT,
      // TRANSLATORS: one single character to represent 'inode' sort mode
      // TRANSLATORS: no need to translate 'sort', it's just a context prefix
      N_ ("sort|i"), N_ ("&Inode"), TRUE, TRUE, string_inode, (GCompareFunc) sort_inode },
    { "nuid", 5, FALSE, J_RIGHT, "", N_ ("UID"), FALSE, FALSE, string_file_nuid, NULL },
    { "ngid", 5, FALSE, J_RIGHT, "", N_ ("GID"), FALSE, FALSE, string_file_ngid, NULL },
    { "owner", 8, FALSE, J_LEFT_FIT, "", N_ ("Owner"), FALSE, TRUE, string_file_owner, NULL },
    { "group", 8, FALSE, J_LEFT_FIT, "", N_ ("Group"), FALSE, TRUE, string_file_group, NULL },
    { "mark", 1, FALSE, J_RIGHT, "", " ", FALSE, TRUE, string_marked, NULL },
    { "|", 1, FALSE, J_RIGHT, "", " ", FALSE, TRUE, NULL, NULL },
    { "space", 1, FALSE, J_RIGHT, "", " ", FALSE, TRUE, string_space, NULL },
    { "dot", 1, FALSE, J_RIGHT, "", " ", FALSE, FALSE, string_dot, NULL },
    { NULL, 0, FALSE, J_RIGHT, NULL, NULL, FALSE, FALSE, NULL, NULL },
};

static char *panel_sort_up_char = NULL;
static char *panel_sort_down_char = NULL;
static int panel_sort_up_indicator_width = 0;
static int panel_sort_down_indicator_width = 0;

static char *panel_hiddenfiles_show_char = NULL;
static char *panel_hiddenfiles_hide_char = NULL;
static char *panel_history_prev_item_char = NULL;
static char *panel_history_next_item_char = NULL;
static char *panel_history_show_list_char = NULL;
static char *panel_filename_scroll_left_char = NULL;
static char *panel_filename_scroll_right_char = NULL;

/* Panel that selection started */
static WPanel *mouse_mark_panel = NULL;

static gboolean mouse_marking = FALSE;
static int state_mark = 0;

static GString *string_file_name_buffer;

/* --------------------------------------------------------------------------------------------- */
/*** file scope functions ************************************************************************/
/* --------------------------------------------------------------------------------------------- */

static panelized_descr_t *
panelized_descr_new (void)
{
    panelized_descr_t *p;

    p = g_new0 (panelized_descr_t, 1);
    p->list.len = -1;

    return p;
}

/* --------------------------------------------------------------------------------------------- */

static void
panelized_descr_free (panelized_descr_t *p)
{
    if (p != NULL)
    {
        dir_list_free_list (&p->list);
        vfs_path_free (p->root_vpath, TRUE);
        g_free (p);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
set_colors (const WPanel *panel)
{
    (void) panel;

    tty_set_normal_attrs ();
    tty_setcolor (CORE_NORMAL_COLOR);
}

/* --------------------------------------------------------------------------------------------- */
/** Delete format_item_t object */

static void
format_item_free (format_item_t *format)
{
    g_free (format->title);
    g_free (format);
}

/* --------------------------------------------------------------------------------------------- */
/** Extract the number of available lines in a panel */

static int
panel_lines (const WPanel *p)
{
    // 3 lines are: top frame, column header, bottom frame
    return (CONST_WIDGET (p)->rect.lines - 3 - (panels_options.show_mini_info ? 2 : 0));
}

/* --------------------------------------------------------------------------------------------- */
/** This code relies on the default justification!!! */

static void
add_permission_string (const char *dest, int width, file_entry_t *fe, file_attr_t attr, int color,
                       gboolean is_octal)
{
    int i, r, l;

    l = get_user_permissions (&fe->st);

    if (is_octal)
    {
        // Place of the access bit in octal mode
        l = width + l - 3;
        r = l + 1;
    }
    else
    {
        // The same to the triplet in string mode
        l = l * 3 + 1;
        r = l + 3;
    }

    for (i = 0; i < width; i++)
    {
        if (i >= l && i < r)
        {
            if (attr == FATTR_CURRENT || attr == FATTR_MARKED_CURRENT)
                tty_setcolor (CORE_MARKED_SELECTED_COLOR);
            else
                tty_setcolor (CORE_MARKED_COLOR);
        }
        else
            tty_setcolor (color);

        tty_print_char (dest[i]);
    }
}

/* --------------------------------------------------------------------------------------------- */
/** String representations of various file attributes name */

static const char *
string_file_name (const file_entry_t *fe, int len)
{
    (void) len;

    mc_g_string_copy (string_file_name_buffer, fe->fname);

    return string_file_name_buffer->str;
}

/* --------------------------------------------------------------------------------------------- */

static unsigned int
ilog10 (dev_t n)
{
    unsigned int digits = 0;

    do
    {
        digits++;
        n /= 10;
    }
    while (n != 0);

    return digits;
}

/* --------------------------------------------------------------------------------------------- */

static void
format_device_number (char *buf, size_t bufsize, dev_t dev)
{
    dev_t major_dev, minor_dev;
    unsigned int major_digits, minor_digits;

    major_dev = major (dev);
    major_digits = ilog10 (major_dev);

    minor_dev = minor (dev);
    minor_digits = ilog10 (minor_dev);

    g_assert (bufsize >= 1);

    if (major_digits + 1 + minor_digits + 1 <= bufsize)
        g_snprintf (buf, bufsize, "%lu,%lu", (unsigned long) major_dev, (unsigned long) minor_dev);
    else
        g_strlcpy (buf, _ ("[dev]"), bufsize);
}

/* --------------------------------------------------------------------------------------------- */
/** size */

static const char *
string_file_size (const file_entry_t *fe, int len)
{
    static char buffer[BUF_TINY];

    // Don't ever show size of ".." since we don't calculate it
    if (DIR_IS_DOTDOT (fe->fname->str))
        return _ ("UP--DIR");

#ifdef HAVE_STRUCT_STAT_ST_RDEV
    if (S_ISBLK (fe->st.st_mode) || S_ISCHR (fe->st.st_mode))
        format_device_number (buffer, len + 1, fe->st.st_rdev);
    else
#endif
        size_trunc_len (buffer, (unsigned int) len, fe->st.st_size, 0, panels_options.kilobyte_si);

    return buffer;
}

/* --------------------------------------------------------------------------------------------- */
/** bsize */

static const char *
string_file_size_brief (const file_entry_t *fe, int len)
{
    if (S_ISLNK (fe->st.st_mode) && !link_isdir (fe))
        return _ ("SYMLINK");

    if ((S_ISDIR (fe->st.st_mode) || link_isdir (fe)) && !fe->f.dir_size_computed
        && !DIR_IS_DOTDOT (fe->fname->str))
        return _ ("SUB-DIR");

    return string_file_size (fe, len);
}

/* --------------------------------------------------------------------------------------------- */
/** This functions return a string representation of a file entry type */

static const char *
string_file_type (const file_entry_t *fe, int len)
{
    static char buffer[2];

    (void) len;

    if (S_ISDIR (fe->st.st_mode))
        buffer[0] = PATH_SEP;
    else if (S_ISLNK (fe->st.st_mode))
    {
        if (link_isdir (fe))
            buffer[0] = '~';
        else if (fe->f.stale_link != 0)
            buffer[0] = '!';
        else
            buffer[0] = '@';
    }
    else if (S_ISCHR (fe->st.st_mode))
        buffer[0] = '-';
    else if (S_ISSOCK (fe->st.st_mode))
        buffer[0] = '=';
    else if (S_ISDOOR (fe->st.st_mode))
        buffer[0] = '>';
    else if (S_ISBLK (fe->st.st_mode))
        buffer[0] = '+';
    else if (S_ISFIFO (fe->st.st_mode))
        buffer[0] = '|';
    else if (S_ISNAM (fe->st.st_mode))
        buffer[0] = '#';
    else if (!S_ISREG (fe->st.st_mode))
        buffer[0] = '?';  // non-regular of unknown kind
    else if (is_exe (fe->st.st_mode))
        buffer[0] = '*';
    else
        buffer[0] = ' ';
    buffer[1] = '\0';
    return buffer;
}

/* --------------------------------------------------------------------------------------------- */
/** mtime */

static const char *
string_file_mtime (const file_entry_t *fe, int len)
{
    (void) len;

    return file_date (fe->st.st_mtime);
}

/* --------------------------------------------------------------------------------------------- */
/** atime */

static const char *
string_file_atime (const file_entry_t *fe, int len)
{
    (void) len;

    return file_date (fe->st.st_atime);
}

/* --------------------------------------------------------------------------------------------- */
/** ctime */

static const char *
string_file_ctime (const file_entry_t *fe, int len)
{
    (void) len;

    return file_date (fe->st.st_ctime);
}

/* --------------------------------------------------------------------------------------------- */
/** perm */

static const char *
string_file_permission (const file_entry_t *fe, int len)
{
    (void) len;

    return string_perm (fe->st.st_mode);
}

/* --------------------------------------------------------------------------------------------- */
/** mode */

static const char *
string_file_perm_octal (const file_entry_t *fe, int len)
{
    static char buffer[10];

    (void) len;

    g_snprintf (buffer, sizeof (buffer), "0%06lo", (unsigned long) fe->st.st_mode);
    return buffer;
}

/* --------------------------------------------------------------------------------------------- */
/** nlink */

static const char *
string_file_nlinks (const file_entry_t *fe, int len)
{
    static char buffer[BUF_TINY];

    (void) len;

    g_snprintf (buffer, sizeof (buffer), "%16d", (int) fe->st.st_nlink);
    return buffer;
}

/* --------------------------------------------------------------------------------------------- */
/** inode */

static const char *
string_inode (const file_entry_t *fe, int len)
{
    static char buffer[10];

    (void) len;

    g_snprintf (buffer, sizeof (buffer), "%lu", (unsigned long) fe->st.st_ino);
    return buffer;
}

/* --------------------------------------------------------------------------------------------- */
/** nuid */

static const char *
string_file_nuid (const file_entry_t *fe, int len)
{
    static char buffer[10];

    (void) len;

    g_snprintf (buffer, sizeof (buffer), "%lu", (unsigned long) fe->st.st_uid);
    return buffer;
}

/* --------------------------------------------------------------------------------------------- */
/** ngid */

static const char *
string_file_ngid (const file_entry_t *fe, int len)
{
    static char buffer[10];

    (void) len;

    g_snprintf (buffer, sizeof (buffer), "%lu", (unsigned long) fe->st.st_gid);
    return buffer;
}

/* --------------------------------------------------------------------------------------------- */
/** owner */

static const char *
string_file_owner (const file_entry_t *fe, int len)
{
    (void) len;

    return get_owner (fe->st.st_uid);
}

/* --------------------------------------------------------------------------------------------- */
/** group */

static const char *
string_file_group (const file_entry_t *fe, int len)
{
    (void) len;

    return get_group (fe->st.st_gid);
}

/* --------------------------------------------------------------------------------------------- */
/** mark */

static const char *
string_marked (const file_entry_t *fe, int len)
{
    (void) len;

    return fe->f.marked != 0 ? "*" : " ";
}

/* --------------------------------------------------------------------------------------------- */
/** space */

static const char *
string_space (const file_entry_t *fe, int len)
{
    (void) fe;
    (void) len;

    return " ";
}

/* --------------------------------------------------------------------------------------------- */
/** dot */

static const char *
string_dot (const file_entry_t *fe, int len)
{
    (void) fe;
    (void) len;

    return ".";
}

/* --------------------------------------------------------------------------------------------- */

static int
file_compute_color (const file_attr_t attr, file_entry_t *fe)
{
    switch (attr)
    {
    case FATTR_CURRENT:
        return CORE_SELECTED_COLOR;
    case FATTR_MARKED:
        return CORE_MARKED_COLOR;
    case FATTR_MARKED_CURRENT:
        return CORE_MARKED_SELECTED_COLOR;
    case FATTR_STATUS:
        return CORE_NORMAL_COLOR;
    case FATTR_NORMAL:
    default:
        if (!panels_options.filetype_mode)
            return CORE_NORMAL_COLOR;
    }

    return mc_fhl_get_color (mc_filehighlight, fe);
}

/* --------------------------------------------------------------------------------------------- */
/** Returns the number of items in the given panel */

static int
panel_items (const WPanel *p)
{
    return panel_lines (p) * p->list_cols;
}

/* --------------------------------------------------------------------------------------------- */
/** Formats the file number file_index of panel in the buffer dest */

static filename_scroll_flag_t
format_file (WPanel *panel, int file_index, int width, file_attr_t attr, gboolean isstatus,
             int *field_length)
{
    int color = CORE_NORMAL_COLOR;
    int length = 0;
    GSList *format, *home;
    file_entry_t *fe = NULL;
    filename_scroll_flag_t res = FILENAME_NOSCROLL;

    *field_length = 0;

    if (panel->dir.len != 0 && file_index < panel->dir.len)
    {
        fe = &panel->dir.list[file_index];
        color = file_compute_color (attr, fe);
    }

    home = isstatus ? panel->status_format : panel->format;

    for (format = home; format != NULL && length != width; format = g_slist_next (format))
    {
        format_item_t *fi = (format_item_t *) format->data;

        if (fi->string_fn != NULL)
        {
            const char *txt = " ";
            int len, perm = 0;
            const char *prepared_text;
            int name_offset = 0;

            if (fe != NULL)
                txt = fi->string_fn (fe, fi->field_len);

            len = fi->field_len;
            if (len + length > width)
                len = width - length;
            if (len <= 0)
                break;

            if (!isstatus && strcmp (fi->id, "name") == 0)
            {
                const int str_len = str_length (txt);
                const unsigned int len_diff = (unsigned int) DOZ (str_len, len);

                *field_length = len + 1;

                panel->max_shift = MAX (panel->max_shift, len_diff);

                if (len_diff != 0)
                {
                    const unsigned int shift = MIN (panel->content_shift, len_diff);

                    if (shift != 0)
                        res |= FILENAME_SCROLL_LEFT;

                    name_offset = str_offset_to_pos (txt, shift);
                    if (str_length (txt + name_offset) > len)
                        res |= FILENAME_SCROLL_RIGHT;
                }
            }

            if (panels_options.permission_mode)
            {
                if (strcmp (fi->id, "perm") == 0)
                    perm = 1;
                else if (strcmp (fi->id, "mode") == 0)
                    perm = 2;
            }

            tty_setcolor (color);

            if (!isstatus)
                prepared_text = str_fit_to_term (txt + name_offset, len, HIDE_FIT (fi->just_mode));
            else
                prepared_text = str_fit_to_term (txt, len, fi->just_mode);

            if (perm != 0 && fe != NULL)
                add_permission_string (prepared_text, fi->field_len, fe, attr, color, perm != 1);
            else
                tty_print_string (prepared_text);

            length += len;
        }
        else
        {
            if (attr == FATTR_CURRENT || attr == FATTR_MARKED_CURRENT)
                tty_setcolor (CORE_SELECTED_COLOR);
            else
                tty_setcolor (CORE_FRAME_COLOR);
            tty_print_one_vline (TRUE);
            length++;
        }
    }

    if (length < width)
    {
        int y, x;

        tty_getyx (&y, &x);
        tty_draw_hline (y, x, ' ', width - length);
    }

    return res;
}

/* --------------------------------------------------------------------------------------------- */

static void
repaint_file (WPanel *panel, int file_index, file_attr_t attr)
{
    Widget *w = WIDGET (panel);

    int nth_column = 0;
    int width;
    int offset = 0;
    filename_scroll_flag_t ret_frm;
    int ypos = 0;
    int fln = 0;

    // Divide into panel->list_cols equally wide columns, plus maybe some leftover space: #4906
    width = w->rect.cols - 1;

    nth_column = (file_index - panel->top) / panel_lines (panel);
    width /= panel->list_cols;

    offset = width * nth_column;

    if (nth_column + 1 >= panel->list_cols)
        width = w->rect.cols - offset - 1;

    width--;

    // Nothing to paint
    if (width <= 0)
        return;

    ypos = file_index - panel->top;
    ypos %= panel_lines (panel);

    ypos += 2;  // top frame and header
    widget_gotoyx (w, ypos, offset + 1);

    ret_frm = format_file (panel, file_index, width, attr, FALSE, &fln);

    if (nth_column + 1 < panel->list_cols)
    {
        tty_setcolor (CORE_FRAME_COLOR);
        tty_print_one_vline (TRUE);
    }

    if (ret_frm != FILENAME_NOSCROLL)
    {
        if (panel->list_cols == 1 && fln > 0)
        {
            if (panel->list_format != list_long)
                width = fln;
            else
            {
                offset = width - fln + 1;
                width = fln - 1;
            }
        }

        const int file_color = attr == FATTR_CURRENT || attr == FATTR_MARKED_CURRENT
            ? CORE_SELECTED_COLOR
            : CORE_NORMAL_COLOR;

        if ((ret_frm & FILENAME_SCROLL_LEFT) != 0)
        {
            const int scroll_left_char_color =
                panel->list_format == list_long ? file_color : CORE_NORMAL_COLOR;

            widget_gotoyx (w, ypos, offset);
            tty_setcolor (scroll_left_char_color);
            tty_print_string (panel_filename_scroll_left_char);
        }

        if ((ret_frm & FILENAME_SCROLL_RIGHT) != 0)
        {
            offset += width + 1;

            const int scroll_right_char_color =
                panel->list_format != list_long && g_slist_length (panel->format) > 2
                ? file_color
                : CORE_NORMAL_COLOR;

            widget_gotoyx (w, ypos, offset);
            tty_setcolor (scroll_right_char_color);
            tty_print_string (panel_filename_scroll_right_char);
        }
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
repaint_status (WPanel *panel)
{
    int width;

    width = WIDGET (panel)->rect.cols - 2;
    if (width > 0)
    {
        int fln = 0;

        (void) format_file (panel, panel->current, width, FATTR_STATUS, TRUE, &fln);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
display_mini_info (WPanel *panel)
{
    Widget *w = WIDGET (panel);
    const file_entry_t *fe;

    if (!panels_options.show_mini_info)
        return;

    widget_gotoyx (w, panel_lines (panel) + 3, 1);

    if (panel->quick_search.active)
    {
        tty_setcolor (CORE_INPUT_COLOR);
        tty_print_char ('/');
        tty_print_string (
            str_fit_to_term (panel->quick_search.buffer->str, w->rect.cols - 3, J_LEFT));
        return;
    }

    // Status resolves links and show them
    set_colors (panel);

    fe = panel_current_entry (panel);

    if (fe == NULL)
        // NULL is in case of filter that doesn't match anything
        repaint_status (panel);
    else if (S_ISLNK (fe->st.st_mode))
    {
        char link_target[MC_MAXPATHLEN];
        vfs_path_t *lc_link_vpath;
        int len;

        lc_link_vpath = vfs_path_append_new (panel->cwd_vpath, fe->fname->str, (char *) NULL);
        len = mc_readlink (lc_link_vpath, link_target, MC_MAXPATHLEN - 1);
        vfs_path_free (lc_link_vpath, TRUE);
        if (len > 0)
        {
            link_target[len] = 0;
            tty_print_string ("-> ");
            tty_print_string (str_fit_to_term (link_target, w->rect.cols - 5, J_LEFT_FIT));
        }
        else
            tty_print_string (str_fit_to_term (_ ("<readlink failed>"), w->rect.cols - 2, J_LEFT));
    }
    else if (DIR_IS_DOTDOT (fe->fname->str))
    {
        /* FIXME:
         * while loading directory (dir_list_load() and dir_list_reload()),
         * the actual stat info about ".." directory isn't got;
         * so just don't display incorrect info about ".." directory */
        tty_print_string (str_fit_to_term (_ ("UP--DIR"), w->rect.cols - 2, J_LEFT));
    }
    else
        // Default behavior
        repaint_status (panel);
}

/* --------------------------------------------------------------------------------------------- */

static void
paint_dir (WPanel *panel)
{
    int i;
    int items;  // Number of items

    items = panel_items (panel);
    // reset max len of filename because we have the new max length for the new file list
    panel->max_shift = 0;

    for (i = 0; i < items; i++)
    {
        file_attr_t attr = FATTR_NORMAL;  // Color value of the line
        int n;
        gboolean marked;

        n = i + panel->top;
        marked = (panel->dir.list[n].f.marked != 0);

        if (n < panel->dir.len)
        {
            if (panel->current == n && widget_get_state (WIDGET (panel), WST_FOCUSED))
                attr = marked ? FATTR_MARKED_CURRENT : FATTR_CURRENT;
            else if (marked)
                attr = FATTR_MARKED;
        }

        repaint_file (panel, n, attr);
    }

    tty_set_normal_attrs ();
}

/* --------------------------------------------------------------------------------------------- */

static void
display_total_marked_size (const WPanel *panel, int y, int x, gboolean size_only)
{
    const Widget *w = CONST_WIDGET (panel);

    char buffer[BUF_SMALL], b_bytes[BUF_SMALL];
    const char *buf;
    int cols;

    if (panel->marked <= 0)
        return;

    buf = size_only ? b_bytes : buffer;
    cols = w->rect.cols - 2;

    g_strlcpy (b_bytes, size_trunc_sep (panel->total, panels_options.kilobyte_si),
               sizeof (b_bytes));

    if (!size_only)
        g_snprintf (buffer, sizeof (buffer),
                    ngettext ("%s in %d file", "%s in %d files", panel->marked), b_bytes,
                    panel->marked);

    // don't forget spaces around buffer content
    buf = str_trunc (buf, cols - 4);

    if (x < 0)
        // center in panel
        x = (w->rect.cols - str_term_width1 (buf)) / 2 - 1;

    /*
     * y == panel_lines (panel) + 2  for mini_info_separator
     * y == w->lines - 1             for panel bottom frame
     */
    widget_gotoyx (w, y, x);
    tty_setcolor (CORE_MARKED_COLOR);
    tty_printf (" %s ", buf);
}

/* --------------------------------------------------------------------------------------------- */

static void
mini_info_separator (const WPanel *panel)
{
    if (panels_options.show_mini_info)
    {
        int y;

        y = panel_lines (panel) + 2;

        tty_setcolor (CORE_NORMAL_COLOR);
        /* Status displays total marked size.
         * Centered in panel, full format. */
        display_total_marked_size (panel, y, -1, FALSE);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
show_free_space (const WPanel *panel)
{
    // Used to figure out how many free space we have
    static struct my_statfs myfs_stats;
    // Old current working directory for displaying free space
    static char *old_cwd = NULL;

    // Don't try to stat non-local fs
    if (!vfs_file_is_local (panel->cwd_vpath) || !free_space)
        return;

    if (old_cwd == NULL || strcmp (old_cwd, vfs_path_as_str (panel->cwd_vpath)) != 0)
    {
        char rpath[PATH_MAX];

        init_my_statfs ();
        g_free (old_cwd);
        old_cwd = g_strdup (vfs_path_as_str (panel->cwd_vpath));

        if (mc_realpath (old_cwd, rpath) == NULL)
            return;

        my_statfs (&myfs_stats, rpath);
    }

    if (myfs_stats.avail != 0 || myfs_stats.total != 0)
    {
        const Widget *w = CONST_WIDGET (panel);
        char buffer1[6], buffer2[6], tmp[BUF_SMALL];

        size_trunc_len (buffer1, sizeof (buffer1) - 1, myfs_stats.avail, 1,
                        panels_options.kilobyte_si);
        size_trunc_len (buffer2, sizeof (buffer2) - 1, myfs_stats.total, 1,
                        panels_options.kilobyte_si);
        g_snprintf (tmp, sizeof (tmp), " %s / %s (%d%%) ", buffer1, buffer2,
                    myfs_stats.total == 0
                        ? 0
                        : (int) (100 * (long double) myfs_stats.avail / myfs_stats.total));
        widget_gotoyx (w, w->rect.lines - 1, w->rect.cols - 2 - (int) strlen (tmp));
        tty_setcolor (CORE_NORMAL_COLOR);
        tty_print_string (tmp);
    }
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Prepare path string for showing in panel's header.
 * Passwords will removed, also home dir will replaced by ~
 *
 * @param panel WPanel object
 *
 * @return newly allocated string.
 */

static char *
panel_correct_path_to_show (const WPanel *panel)
{
    vfs_path_t *last_vpath;
    const vfs_path_element_t *path_element;
    char *return_path;
    int elements_count;

    elements_count = vfs_path_elements_count (panel->cwd_vpath);

    // get last path element
    path_element = vfs_path_element_clone (vfs_path_get_by_index (panel->cwd_vpath, -1));

    if (elements_count > 1
        && (strcmp (path_element->class->name, "cpiofs") == 0
            || strcmp (path_element->class->name, "extfs") == 0
            || strcmp (path_element->class->name, "tarfs") == 0))
    {
        const char *archive_name;
        const vfs_path_element_t *prev_path_element;

        // get previous path element for catching archive name
        prev_path_element = vfs_path_get_by_index (panel->cwd_vpath, -2);
        archive_name = strrchr (prev_path_element->path, PATH_SEP);
        if (archive_name != NULL)
            last_vpath = vfs_path_from_str_flags (archive_name + 1, VPF_NO_CANON);
        else
        {
            last_vpath = vfs_path_from_str_flags (prev_path_element->path, VPF_NO_CANON);
            last_vpath->relative = TRUE;
        }
    }
    else
        last_vpath = vfs_path_new (TRUE);

    vfs_path_add_element (last_vpath, path_element);
    return_path = vfs_path_to_str_flags (last_vpath, 0,
                                         VPF_STRIP_HOME | VPF_STRIP_PASSWORD | VPF_HIDE_CHARSET);
    vfs_path_free (last_vpath, TRUE);

    return return_path;
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Get Current path element encoding
 *
 * @param panel WPanel object
 *
 * @return newly allocated string or NULL if path charset is same as system charset
 */

static char *
panel_get_encoding_info_str (const WPanel *panel)
{
    char *ret_str = NULL;
    const vfs_path_element_t *path_element;

    path_element = vfs_path_get_by_index (panel->cwd_vpath, -1);
    if (path_element->encoding != NULL)
        ret_str = g_strdup_printf ("[%s]", path_element->encoding);

    return ret_str;
}

/* --------------------------------------------------------------------------------------------- */

static void
show_vertical_separator_tee (const WPanel *panel, int col)
{
    const Widget *w = CONST_WIDGET (panel);

    widget_gotoyx (w, 0, col);
    tty_print_char (mc_tty_frm[MC_TTY_FRM_DTOPMIDDLE]);

    if (panels_options.show_mini_info)
    {
        widget_gotoyx (w, w->rect.lines - 3, col);
        tty_print_char (mc_tty_frm[MC_TTY_FRM_BOTTOMMIDDLE]);
    }
    else
    {
        widget_gotoyx (w, w->rect.lines - 1, col);
        tty_print_char (mc_tty_frm[MC_TTY_FRM_DBOTTOMMIDDLE]);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
show_dir (const WPanel *panel)
{
    const Widget *w = CONST_WIDGET (panel);
    gchar *tmp;
    int col, i;

    // paint the basic frame
    tty_set_normal_attrs ();
    tty_setcolor (CORE_FRAME_COLOR);
    tty_draw_box (w->rect.y, w->rect.x, w->rect.lines, w->rect.cols, FALSE);

    // paint the mini info's separator line
    if (panels_options.show_mini_info)
    {
        int y;

        y = panel_lines (panel) + 2;

        widget_gotoyx (w, y, 0);
        tty_print_char (mc_tty_frm[MC_TTY_FRM_DLEFTMIDDLE]);
        tty_draw_hline (w->rect.y + y, w->rect.x + 1, mc_tty_frm[MC_TTY_FRM_HORIZ],
                        w->rect.cols - 2);
        widget_gotoyx (w, y, w->rect.cols - 1);
        tty_print_char (mc_tty_frm[MC_TTY_FRM_DRIGHTMIDDLE]);
    }

    // paint the tee characters at the top and bottom of inner vertical lines
    col = 0;
    for (i = 0; i < panel->list_cols; i++)
    {
        GSList *format;

        for (format = panel->format; format != NULL; format = g_slist_next (format))
        {
            format_item_t *fi = (format_item_t *) format->data;

            if (fi->string_fn != NULL)
                col += fi->field_len;
            else
                show_vertical_separator_tee (panel, ++col);
        }

        if (i < panel->list_cols - 1)
            show_vertical_separator_tee (panel, ++col);
    }

    widget_gotoyx (w, 0, 1);
    tty_print_string (panel_history_prev_item_char);

    tmp = panels_options.show_dot_files ? panel_hiddenfiles_show_char : panel_hiddenfiles_hide_char;
    tmp = g_strdup_printf ("%s[%s]%s", tmp, panel_history_show_list_char,
                           panel_history_next_item_char);

    widget_gotoyx (w, 0, w->rect.cols - 6);
    tty_print_string (tmp);

    g_free (tmp);

    tty_setcolor (CORE_NORMAL_COLOR);
    widget_gotoyx (w, 0, 3);

    if (panel->is_panelized)
        tty_printf (" %s ", _ ("Panelize"));
    else
    {
        tmp = panel_get_encoding_info_str (panel);
        if (tmp != NULL)
        {
            tty_printf ("%s", tmp);
            widget_gotoyx (w, 0, 3 + strlen (tmp));
            g_free (tmp);
        }
    }

    if (widget_get_state (WIDGET (panel), WST_FOCUSED))
        tty_setcolor (CORE_REVERSE_COLOR);

    tmp = panel_correct_path_to_show (panel);
    tty_printf (" %s ", str_term_trim (tmp, MIN (MAX (w->rect.cols - 12, 0), w->rect.cols)));
    g_free (tmp);

    if (!panels_options.show_mini_info)
    {
        if (panel->marked == 0)
        {
            const file_entry_t *fe;

            fe = panel_current_entry (panel);

            // Show size of current file in the bottom of panel
            if (fe != NULL && S_ISREG (fe->st.st_mode))
            {
                char buffer[BUF_SMALL];

                g_snprintf (buffer, sizeof (buffer), " %s ",
                            size_trunc_sep (fe->st.st_size, panels_options.kilobyte_si));
                tty_setcolor (CORE_NORMAL_COLOR);
                widget_gotoyx (w, w->rect.lines - 1, 4);
                tty_print_string (buffer);
            }
        }
        else
        {
            /* Show total size of marked files
             * In the bottom of panel, display size only. */
            display_total_marked_size (panel, w->rect.lines - 1, 2, TRUE);
        }
    }

    show_free_space (panel);

    if (widget_get_state (WIDGET (panel), WST_FOCUSED))
        tty_set_normal_attrs ();
}

/* --------------------------------------------------------------------------------------------- */

static void
adjust_top_file (WPanel *panel)
{
    int items;

    items = panel_items (panel);

    if (panel->dir.len <= items || panel->current < 0)
    {
        // If all files fit, show them all.
        // panel->current < 0 is in case of filter that doesn't match anything, keep it.
        panel->top = 0;
    }
    else
    {
        int i;

        // Update panel->current to avoid out of range in panel->dir.list[panel->current].
        panel->current = CLAMP (panel->current, 0, panel->dir.len - 1);

        /* top_file has to be in the range [current-items+1, current] so that
           the current file is visible.
           top_file should be in the range [0, count-items] so that there's
           no empty space wasted.
           Within these ranges, adjust it by as little as possible. */

        if (panel->top < 0)
            panel->top = 0;

        i = panel->current - items + 1;
        if (panel->top < i)
            panel->top = i;

        i = panel->dir.len - items;
        if (panel->top > i)
            panel->top = i;

        if (panel->top > panel->current)
            panel->top = panel->current;
    }
}

/* --------------------------------------------------------------------------------------------- */
/** add "#enc:encoding" to end of path */
/* if path ends width a previous #enc:, only encoding is changed no additional
 * #enc: is appended
 * return new string
 */

static char *
panel_save_name (WPanel *panel)
{
    // If the program is shutting down
    if ((mc_global.midnight_shutdown && auto_save_setup) || saving_setup)
        return g_strdup (panel->name);

    return g_strconcat ("Temporal:", panel->name, (char *) NULL);
}

/* --------------------------------------------------------------------------------------------- */

static void
directory_history_add (WPanel *panel, const vfs_path_t *vpath)
{
    char *tmp;

    tmp = vfs_path_to_str_flags (vpath, 0, VPF_STRIP_PASSWORD);
    panel->dir_history.list = list_append_unique (panel->dir_history.list, tmp);
    panel->dir_history.current = panel->dir_history.list;
}

/* --------------------------------------------------------------------------------------------- */

/* "history_load" event handler */
static gboolean
panel_load_history (const gchar *event_group_name, const gchar *event_name, gpointer init_data,
                    gpointer data)
{
    WPanel *p = PANEL (init_data);
    ev_history_load_save_t *ev = (ev_history_load_save_t *) data;

    (void) event_group_name;
    (void) event_name;

    if (ev->receiver == NULL || ev->receiver == WIDGET (p))
    {
        if (ev->cfg != NULL)
            p->dir_history.list = mc_config_history_load (ev->cfg, p->dir_history.name);
        else
            p->dir_history.list = mc_config_history_get (p->dir_history.name);

        directory_history_add (p, p->cwd_vpath);
    }

    return TRUE;
}

/* --------------------------------------------------------------------------------------------- */

/* "history_save" event handler */
static gboolean
panel_save_history (const gchar *event_group_name, const gchar *event_name, gpointer init_data,
                    gpointer data)
{
    WPanel *p = PANEL (init_data);
    ev_history_load_save_t *ev = (ev_history_load_save_t *) data;

    (void) event_group_name;
    (void) event_name;

    mc_config_history_save (ev->cfg, p->dir_history.name, p->dir_history.list);

    return TRUE;
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_destroy (WPanel *p)
{
    size_t i;

    if (panels_options.auto_save_setup)
    {
        char *name;

        name = panel_save_name (p);
        panel_save_setup (p, name);
        g_free (name);
    }

    panel_clean_dir (p);

    // clean history
    if (p->dir_history.list != NULL)
    {
        // directory history is already saved before this moment
        p->dir_history.list = g_list_first (p->dir_history.list);
        g_list_free_full (p->dir_history.list, g_free);
    }
    g_free (p->dir_history.name);

    file_filter_clear (&p->filter);

    g_slist_free_full (p->format, (GDestroyNotify) format_item_free);
    g_slist_free_full (p->status_format, (GDestroyNotify) format_item_free);

    g_free (p->user_format);
    for (i = 0; i < LIST_FORMATS; i++)
        g_free (p->user_status_format[i]);

    g_free (p->name);

    panelized_descr_free (p->panelized_descr);

    g_string_free (p->quick_search.buffer, TRUE);
    g_string_free (p->quick_search.prev_buffer, TRUE);

    vfs_path_free (p->lwd_vpath, TRUE);
    vfs_path_free (p->cwd_vpath, TRUE);
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_paint_sort_info (const WPanel *panel)
{
    if (*panel->sort_field->hotkey != '\0')
    {
        char str[BUF_TINY];

        if (panel->sort_info.reverse)
        {
            g_snprintf (str, sizeof (str), "%s%s", panel_sort_up_char,
                        Q_ (panel->sort_field->hotkey));
            panel_sort_up_indicator_width = str_term_width1 (str);
        }
        else
        {
            g_snprintf (str, sizeof (str), "%s%s", panel_sort_down_char,
                        Q_ (panel->sort_field->hotkey));
            panel_sort_down_indicator_width = str_term_width1 (str);
        }
        widget_gotoyx (panel, 1, 1);
        tty_print_string (str);
    }
}

/* --------------------------------------------------------------------------------------------- */

static const char *
panel_get_title_without_hotkey (const char *title)
{
    static char translated_title[BUF_TINY];

    if (title == NULL || title[0] == '\0')
        translated_title[0] = '\0';
    else
    {
        char *hkey;

        g_snprintf (translated_title, sizeof (translated_title), "%s", _ (title));

        hkey = strchr (translated_title, '&');
        if (hkey != NULL && hkey[1] != '\0')
            memmove (hkey, hkey + 1, strlen (hkey));
    }

    return translated_title;
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_print_header (const WPanel *panel)
{
    const Widget *w = CONST_WIDGET (panel);

    int y, x;
    int i;
    GString *format_txt;

    widget_gotoyx (w, 1, 1);
    tty_getyx (&y, &x);
    tty_setcolor (CORE_NORMAL_COLOR);
    tty_draw_hline (y, x, ' ', w->rect.cols - 2);

    format_txt = g_string_new ("");

    for (i = 0; i < panel->list_cols; i++)
    {
        GSList *format;

        for (format = panel->format; format != NULL; format = g_slist_next (format))
        {
            format_item_t *fi = (format_item_t *) format->data;

            if (fi->string_fn != NULL)
            {
                g_string_set_size (format_txt, 0);

                if (panel->list_format == list_long && strcmp (fi->id, panel->sort_field->id) == 0)
                    g_string_append (format_txt,
                                     panel->sort_info.reverse ? panel_sort_up_char
                                                              : panel_sort_down_char);

                g_string_append (format_txt, fi->title);

                if (panel->filter.handler != NULL && strcmp (fi->id, "name") == 0)
                {
                    g_string_append (format_txt, " [");
                    g_string_append (format_txt, panel->filter.value);
                    g_string_append (format_txt, "]");
                }

                tty_setcolor (CORE_HEADER_COLOR);
                tty_print_string (str_fit_to_term (format_txt->str, fi->field_len, J_CENTER_LEFT));
            }
            else
            {
                tty_setcolor (CORE_FRAME_COLOR);
                tty_print_one_vline (TRUE);
            }
        }

        if (i < panel->list_cols - 1)
        {
            tty_setcolor (CORE_FRAME_COLOR);
            tty_print_one_vline (TRUE);
        }
    }

    g_string_free (format_txt, TRUE);

    if (panel->list_format != list_long)
        panel_paint_sort_info (panel);
}

/* --------------------------------------------------------------------------------------------- */

static const char *
parse_panel_size (WPanel *panel, const char *format, gboolean isstatus)
{
    panel_display_t frame = frame_half;

    format = skip_separators (format);

    if (strncmp (format, "full", 4) == 0)
    {
        frame = frame_full;
        format += 4;
    }
    else if (strncmp (format, "half", 4) == 0)
    {
        frame = frame_half;
        format += 4;
    }

    if (!isstatus)
    {
        panel->frame_size = frame;
        panel->list_cols = 1;
    }

    // Now, the optional column specifier
    format = skip_separators (format);

    if (g_ascii_isdigit (*format))
    {
        if (!isstatus)
        {
            panel->list_cols = g_ascii_digit_value (*format);
            if (panel->list_cols < 1)
                panel->list_cols = 1;
        }

        format++;
    }

    if (!isstatus)
        panel_update_cols (WIDGET (panel), panel->frame_size);

    return skip_separators (format);
}

/* --------------------------------------------------------------------------------------------- */

/* Format is:

   all              := panel_format? format
   panel_format     := [full|half] [1-9]
   format           := one_format_item_t
                     | format , one_format_item_t

   one_format_item_t := just format.id [opt_size]
   just              := [<=>]
   opt_size          := : size [opt_expand]
   size              := [0-9]+
   opt_expand        := +

 */

static GSList *
parse_display_format (WPanel *panel, const char *format, char **error, gboolean isstatus,
                      int *res_total_cols)
{
    GSList *home = NULL;  // The formats we return
    int total_cols = 0;   // Used columns by the format
    size_t i;

    static size_t i18n_timelength = 0;  // flag: check ?Time length at startup

    *error = NULL;

    if (i18n_timelength == 0)
    {
        i18n_timelength = i18n_checktimelength ();  // Mustn't be 0

        for (i = 0; panel_fields[i].id != NULL; i++)
            if (strcmp ("time", panel_fields[i].id + 1) == 0)
                panel_fields[i].min_size = i18n_timelength;
    }

    /*
     * This makes sure that the panel and mini status full/half mode
     * setting is equal
     */
    format = parse_panel_size (panel, format, isstatus);

    while (*format != '\0')
    {  // format can be an empty string
        format_item_t *darr;
        align_crt_t justify;          // Which mode.
        gboolean set_justify = TRUE;  // flag: set justification mode?
        gboolean found = FALSE;
        size_t klen = 0;

        darr = g_new0 (format_item_t, 1);
        home = g_slist_append (home, darr);

        format = skip_separators (format);

        switch (*format)
        {
        case '<':
            justify = J_LEFT;
            format = skip_separators (format + 1);
            break;
        case '=':
            justify = J_CENTER;
            format = skip_separators (format + 1);
            break;
        case '>':
            justify = J_RIGHT;
            format = skip_separators (format + 1);
            break;
        default:
            justify = J_LEFT;
            set_justify = FALSE;
            break;
        }

        for (i = 0; !found && panel_fields[i].id != NULL; i++)
        {
            klen = strlen (panel_fields[i].id);
            found = strncmp (format, panel_fields[i].id, klen) == 0;
        }

        if (found)
        {
            i--;
            format += klen;

            darr->requested_field_len = panel_fields[i].min_size;
            darr->string_fn = panel_fields[i].string_fn;
            darr->title = g_strdup (panel_get_title_without_hotkey (panel_fields[i].title_hotkey));
            darr->id = panel_fields[i].id;
            darr->expand = panel_fields[i].expands;
            darr->just_mode = panel_fields[i].default_just;

            if (set_justify)
            {
                if (IS_FIT (darr->just_mode))
                    darr->just_mode = MAKE_FIT (justify);
                else
                    darr->just_mode = justify;
            }

            format = skip_separators (format);

            // If we have a size specifier
            if (*format == ':')
            {
                int req_length;

                /* If the size was specified, we don't want
                 * auto-expansion by default
                 */
                darr->expand = FALSE;
                format++;
                req_length = atoi (format);
                darr->requested_field_len = req_length;

                format = skip_numbers (format);

                // Now, if they insist on expansion
                if (*format == '+')
                {
                    darr->expand = TRUE;
                    format++;
                }
            }
        }
        else
        {
            size_t pos;
            char *tmp_format;

            pos = strlen (format);
            if (pos > 8)
                pos = 8;

            tmp_format = g_strndup (format, pos);
            g_slist_free_full (home, (GDestroyNotify) format_item_free);
            *error =
                g_strconcat (_ ("Unknown tag on display format:"), " ", tmp_format, (char *) NULL);
            g_free (tmp_format);

            return NULL;
        }

        total_cols += darr->requested_field_len;
    }

    *res_total_cols = total_cols;
    return home;
}

/* --------------------------------------------------------------------------------------------- */

static GSList *
use_display_format (WPanel *panel, const char *format, char **error, gboolean isstatus)
{
#define MAX_EXPAND 4
    int expand_top = 0;  // Max used element in expand
    int usable_columns;  // Usable columns in the panel
    int total_cols = 0;
    GSList *darr, *home;

    if (format == NULL)
        format = DEFAULT_USER_FORMAT;

    home = parse_display_format (panel, format, error, isstatus, &total_cols);

    if (*error != NULL)
        return NULL;

    panel->dirty = TRUE;

    // Divide into panel->list_cols equally wide columns, plus maybe some leftover space: #4906
    usable_columns = WIDGET (panel)->rect.cols - 1;
    // Status needn't to be split
    if (!isstatus)
        usable_columns /= panel->list_cols;
    usable_columns--;

    // Look for the expandable fields and set field_len based on the requested field len
    for (darr = home; darr != NULL && expand_top < MAX_EXPAND; darr = g_slist_next (darr))
    {
        format_item_t *fi = (format_item_t *) darr->data;

        fi->field_len = fi->requested_field_len;
        if (fi->expand)
            expand_top++;
    }

    // If we used more columns than the available columns, adjust that
    if (total_cols > usable_columns)
    {
        int dif;
        int pdif = 0;

        dif = total_cols - usable_columns;

        while (dif != 0 && pdif != dif)
        {
            pdif = dif;

            for (darr = home; darr != NULL; darr = g_slist_next (darr))
            {
                format_item_t *fi = (format_item_t *) darr->data;

                if (dif != 0 && fi->field_len != 1)
                {
                    fi->field_len--;
                    dif--;
                }
            }
        }

        total_cols = usable_columns;  // give up, the rest should be truncated
    }

    // Expand the available space
    if (usable_columns > total_cols && expand_top != 0)
    {
        int i;
        int spaces;

        spaces = (usable_columns - total_cols) / expand_top;

        for (i = 0, darr = home; darr != NULL && i < expand_top; darr = g_slist_next (darr))
        {
            format_item_t *fi = (format_item_t *) darr->data;

            if (fi->expand)
            {
                fi->field_len += spaces;
                if (i == 0)
                    fi->field_len += (usable_columns - total_cols) % expand_top;
                i++;
            }
        }
    }

    return home;
}

/* --------------------------------------------------------------------------------------------- */
/** Given the panel->view_type returns the format string to be parsed */

static const char *
panel_format (WPanel *panel)
{
    switch (panel->list_format)
    {
    case list_long:
        return "full perm space nlink space owner space group space size space mtime space name";

    case list_brief:
    {
        static char format[BUF_TINY];
        int brief_cols = panel->brief_cols;

        if (brief_cols < 1)
            brief_cols = 2;

        if (brief_cols > 9)
            brief_cols = 9;

        g_snprintf (format, sizeof (format), "half %d type name", brief_cols);
        return format;
    }

    case list_user:
        return panel->user_format;

    default:
    case list_full:
        return "half type name | size | mtime";
    }
}

/* --------------------------------------------------------------------------------------------- */

static const char *
mini_status_format (WPanel *panel)
{
    if (panel->user_mini_status)
        return panel->user_status_format[panel->list_format];

    switch (panel->list_format)
    {
    case list_long:
        return "full perm space nlink space owner space group space size space mtime space name";

    case list_brief:
        return "half type name space bsize space perm space";

    case list_full:
        return "half type name";

    default:
    case list_user:
        return panel->user_format;
    }
}

/*                          */
/* Panel operation commands */
/*                          */

/* --------------------------------------------------------------------------------------------- */

static void
cd_up_dir (WPanel *panel)
{
    vfs_path_t *up_dir;

    up_dir = vfs_path_from_str ("..");
    panel_cd (panel, up_dir, cd_exact);
    vfs_path_free (up_dir, TRUE);
}

/* --------------------------------------------------------------------------------------------- */
/** Used to emulate Lynx's entering leaving a directory with the arrow keys */

static cb_ret_t
maybe_cd (WPanel *panel, gboolean move_up_dir)
{
    if (panels_options.navigate_with_arrows && input_is_empty (the_cmdline))
    {
        const file_entry_t *fe;

        if (move_up_dir)
        {
            cd_up_dir (panel);
            return MSG_HANDLED;
        }

        fe = panel_current_entry (panel);

        if (fe != NULL)
        {
            if (S_ISDIR (fe->st.st_mode) || link_isdir (fe))
            {
                vfs_path_t *vpath;

                vpath = vfs_path_from_str (fe->fname->str);
                panel_cd (panel, vpath, cd_exact);
                vfs_path_free (vpath, TRUE);
            }

            return MSG_HANDLED;
        }
    }

    return MSG_NOT_HANDLED;
}

/* --------------------------------------------------------------------------------------------- */

/* if command line is empty then do 'cd ..' */
static cb_ret_t
force_maybe_cd (WPanel *panel)
{
    if (input_is_empty (the_cmdline))
    {
        cd_up_dir (panel);
        return MSG_HANDLED;
    }

    return MSG_NOT_HANDLED;
}

/* --------------------------------------------------------------------------------------------- */

static void
unselect_item (WPanel *panel)
{
    const file_entry_t *fe;

    fe = panel_current_entry (panel);
    repaint_file (panel, panel->current,
                  fe != NULL && fe->f.marked != 0 ? FATTR_MARKED : FATTR_NORMAL);
}

/* --------------------------------------------------------------------------------------------- */
/** Select/unselect all the files like a current file by extension */

static void
panel_select_ext_cmd (WPanel *panel)
{
    const file_entry_t *fe;
    gboolean do_select;
    char *reg_exp, *cur_file_ext;
    mc_search_t *search;
    int i;

    fe = panel_current_entry (panel);
    if (fe == NULL)
        return;

    do_select = (fe->f.marked == 0);

    cur_file_ext = str_regex_escape (extension (fe->fname->str));
    if (cur_file_ext[0] != '\0')
        reg_exp = g_strconcat ("^.*\\.", cur_file_ext, "$", (char *) NULL);
    else
        reg_exp = g_strdup ("^[^\\.]+$");

    g_free (cur_file_ext);

    search = mc_search_new (reg_exp, NULL);
    search->search_type = MC_SEARCH_T_REGEX;
    search->is_case_sensitive = FALSE;

    for (i = 0; i < panel->dir.len; i++)
    {
        fe = &panel->dir.list[i];

        if (DIR_IS_DOTDOT (fe->fname->str) || S_ISDIR (fe->st.st_mode))
            continue;

        if (!mc_search_run (search, fe->fname->str, 0, fe->fname->len, NULL))
            continue;

        do_file_mark (panel, i, do_select ? 1 : 0);
    }

    mc_search_free (search);
    g_free (reg_exp);
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_set_current (WPanel *panel, int i)
{
    if (i != panel->current)
    {
        panel->dirty = TRUE;
        panel->current = i;
        panel->top = panel->current - (WIDGET (panel)->rect.lines - 2) / 2;
        if (panel->top < 0)
            panel->top = 0;
    }
}

/* --------------------------------------------------------------------------------------------- */

static int
panel_current_at_half (const WPanel *panel)
{
    int lines, top;

    lines = panel_lines (panel);

    // define top file of column
    top = panel->top;
    if (panel->list_cols > 1)
        top += lines * ((panel->current - top) / lines);

    return (panel->current - top - lines / 2);
}

/* --------------------------------------------------------------------------------------------- */

static void
move_down (WPanel *panel)
{
    int items;

    if (panel->dir.len == 0)
        return;

    if (panel->current >= panel->dir.len - 1)
    {
        panel->current = panel->dir.len - 1;
        return;
    }

    unselect_item (panel);
    panel->current++;

    items = panel_items (panel);

    if (panels_options.scroll_pages && panel->current - panel->top == items)
    {
        // Scroll window half screen
        panel->top += items / 2;
        if (panel->top > panel->dir.len - items)
            panel->top = panel->dir.len - items;
        paint_dir (panel);
    }
    else if (panels_options.scroll_center && panel_current_at_half (panel) > 0)
    {
        // Scroll window when cursor is halfway down
        panel->top++;
        if (panel->top > panel->dir.len - items)
            panel->top = panel->dir.len - items;
    }
    select_item (panel);
}

/* --------------------------------------------------------------------------------------------- */

static void
move_up (WPanel *panel)
{
    if (panel->dir.len == 0 || panel->current <= 0)
        return;

    unselect_item (panel);
    panel->current--;

    if (panels_options.scroll_pages && panel->current < panel->top)
    {
        // Scroll window half screen
        panel->top -= panel_items (panel) / 2;
        if (panel->top < 0)
            panel->top = 0;
        paint_dir (panel);
    }
    else if (panels_options.scroll_center && panel_current_at_half (panel) < 0)
    {
        // Scroll window when cursor is halfway up
        panel->top--;
        if (panel->top < 0)
            panel->top = 0;
    }
    select_item (panel);
}

/* --------------------------------------------------------------------------------------------- */
/** Changes the current by lines (may be negative) */

static void
panel_move_current (WPanel *panel, int lines)
{
    int new_pos;
    gboolean adjust = FALSE;

    if (panel->dir.len == 0 || panel->current < 0)
        return;

    new_pos = panel->current + lines;
    if (new_pos >= panel->dir.len)
        new_pos = panel->dir.len - 1;

    if (new_pos < 0)
        new_pos = 0;

    unselect_item (panel);
    panel->current = new_pos;

    if (panel->current - panel->top >= panel_items (panel))
    {
        panel->top += lines;
        adjust = TRUE;
    }

    if (panel->current - panel->top < 0)
    {
        panel->top += lines;
        adjust = TRUE;
    }

    if (adjust)
    {
        if (panel->top > panel->current)
            panel->top = panel->current;
        if (panel->top < 0)
            panel->top = 0;
        paint_dir (panel);
    }
    select_item (panel);
}

/* --------------------------------------------------------------------------------------------- */

static cb_ret_t
move_left (WPanel *panel)
{
    if (panel->list_cols > 1)
    {
        panel_move_current (panel, -panel_lines (panel));
        return MSG_HANDLED;
    }

    return maybe_cd (panel, TRUE);  // cd ..
}

/* --------------------------------------------------------------------------------------------- */

static cb_ret_t
move_right (WPanel *panel)
{
    if (panel->list_cols > 1)
    {
        panel_move_current (panel, panel_lines (panel));
        return MSG_HANDLED;
    }

    return maybe_cd (panel, FALSE);  // cd (current)
}

/* --------------------------------------------------------------------------------------------- */

static void
prev_page (WPanel *panel)
{
    int items;

    if (panel->dir.len == 0 || panel->current < 0 || (panel->current == 0 && panel->top == 0))
        return;

    unselect_item (panel);
    items = panel_items (panel);
    if (panel->top < items)
        items = panel->top;
    if (items == 0)
        panel->current = 0;
    else
        panel->current -= items;
    panel->top -= items;

    select_item (panel);
    paint_dir (panel);
}

/* --------------------------------------------------------------------------------------------- */

static void
goto_parent_dir (WPanel *panel)
{
    if (!panel->is_panelized)
        cd_up_dir (panel);
    else
    {
        const file_entry_t *fe;
        GString *fname;
        const char *bname;
        vfs_path_t *dname_vpath;

        fe = panel_current_entry (panel);
        if (fe == NULL)
            return;

        fname = fe->fname;

        if (g_path_is_absolute (fname->str))
            fname = mc_g_string_dup (fname);
        else
        {
            char *fname2;

            fname2 = mc_build_filename (vfs_path_as_str (panel->panelized_descr->root_vpath),
                                        fname->str, (char *) NULL);

            fname = g_string_new_take (fname2);
        }

        bname = x_basename (fname->str);

        if (bname == fname->str)
            dname_vpath = vfs_path_from_str (".");
        else
        {
            g_string_truncate (fname, bname - fname->str);
            dname_vpath = vfs_path_from_str (fname->str);
        }

        panel_cd (panel, dname_vpath, cd_exact);
        panel_set_current_by_name (panel, bname);

        vfs_path_free (dname_vpath, TRUE);
        g_string_free (fname, TRUE);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
next_page (WPanel *panel)
{
    int items;

    if (panel->dir.len == 0 || panel->current < 0 || panel->current == panel->dir.len - 1)
        return;

    unselect_item (panel);
    items = panel_items (panel);
    if (panel->top > panel->dir.len - 2 * items)
        items = panel->dir.len - items - panel->top;
    if (panel->top + items < 0)
        items = -panel->top;
    if (items == 0)
        panel->current = panel->dir.len - 1;
    else
        panel->current += items;
    panel->top += items;

    select_item (panel);
    paint_dir (panel);
}

/* --------------------------------------------------------------------------------------------- */

static void
goto_child_dir (WPanel *panel)
{
    const file_entry_t *fe;

    fe = panel_current_entry (panel);

    if (fe != NULL && (S_ISDIR (fe->st.st_mode) || link_isdir (fe)))
    {
        vfs_path_t *vpath;

        vpath = vfs_path_from_str (fe->fname->str);
        panel_cd (panel, vpath, cd_exact);
        vfs_path_free (vpath, TRUE);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
goto_top_file (WPanel *panel)
{
    if (panel->dir.len == 0 || panel->current < 0)
        return;

    unselect_item (panel);
    panel->current = panel->top;
    select_item (panel);
}

/* --------------------------------------------------------------------------------------------- */

static void
goto_middle_file (WPanel *panel)
{
    if (panel->dir.len == 0 || panel->current < 0)
        return;

    unselect_item (panel);
    panel->current = panel->top + panel_items (panel) / 2;
    panel->current = MIN (panel->current, panel->dir.len - 1);
    select_item (panel);
}

/* --------------------------------------------------------------------------------------------- */

static void
goto_bottom_file (WPanel *panel)
{
    if (panel->dir.len == 0 || panel->current < 0)
        return;

    unselect_item (panel);
    panel->current = panel->top + panel_items (panel) - 1;
    panel->current = MIN (panel->current, panel->dir.len - 1);
    select_item (panel);
}

/* --------------------------------------------------------------------------------------------- */

static void
move_home (WPanel *panel)
{
    if (panel->dir.len == 0 || panel->current <= 0)
        return;

    unselect_item (panel);

    panel->top = 0;
    panel->current = 0;

    paint_dir (panel);
    select_item (panel);
}

/* --------------------------------------------------------------------------------------------- */

static void
move_end (WPanel *panel)
{
    if (panel->dir.len == 0 || panel->current < 0 || panel->current == panel->dir.len - 1)
        return;

    unselect_item (panel);

    panel->current = panel->dir.len - 1;
    paint_dir (panel);
    select_item (panel);
}

/* --------------------------------------------------------------------------------------------- */

static void
do_mark_file (WPanel *panel, mark_act_t do_move)
{
    const file_entry_t *fe;

    fe = panel_current_entry (panel);
    if (fe == NULL)
        return;

    do_file_mark (panel, panel->current, fe->f.marked ? 0 : 1);

    if ((panels_options.mark_moves_down && do_move == MARK_DOWN) || do_move == MARK_FORCE_DOWN)
        move_down (panel);
    else if (do_move == MARK_FORCE_UP)
        move_up (panel);
}

/* --------------------------------------------------------------------------------------------- */

static inline void
mark_file (WPanel *panel)
{
    do_mark_file (panel, MARK_DOWN);
}

/* --------------------------------------------------------------------------------------------- */

static inline void
mark_file_up (WPanel *panel)
{
    do_mark_file (panel, MARK_FORCE_UP);
}

/* --------------------------------------------------------------------------------------------- */

static inline void
mark_file_down (WPanel *panel)
{
    do_mark_file (panel, MARK_FORCE_DOWN);
}

/* --------------------------------------------------------------------------------------------- */

static void
mark_file_right (WPanel *panel)
{
    int lines;

    if (state_mark < 0)
    {
        const file_entry_t *fe;

        fe = panel_current_entry (panel);
        if (fe == NULL)
            return;

        state_mark = fe->f.marked ? 0 : 1;
    }

    lines = panel_lines (panel);
    lines = MIN (lines, panel->dir.len - panel->current - 1);
    for (; lines != 0; lines--)
    {
        do_file_mark (panel, panel->current, state_mark);
        move_down (panel);
    }
    do_file_mark (panel, panel->current, state_mark);
}

/* --------------------------------------------------------------------------------------------- */

static void
mark_file_left (WPanel *panel)
{
    int lines;

    if (state_mark < 0)
    {
        const file_entry_t *fe;

        fe = panel_current_entry (panel);
        if (fe == NULL)
            return;

        state_mark = fe->f.marked ? 0 : 1;
    }

    lines = panel_lines (panel);
    lines = MIN (lines, panel->current + 1);
    for (; lines != 0; lines--)
    {
        do_file_mark (panel, panel->current, state_mark);
        move_up (panel);
    }
    do_file_mark (panel, panel->current, state_mark);
}

/* --------------------------------------------------------------------------------------------- */

static mc_search_t *
panel_select_unselect_files_dialog (select_flags_t *flags, const char *title,
                                    const char *history_name, const char *help_section, char **str)
{
    gboolean files_only = (*flags & SELECT_FILES_ONLY) != 0;
    gboolean case_sens = (*flags & SELECT_MATCH_CASE) != 0;
    gboolean shell_patterns = (*flags & SELECT_SHELL_PATTERNS) != 0;

    char *reg_exp;
    mc_search_t *search;

    quick_widget_t quick_widgets[] = {
        // clang-format off
        QUICK_INPUT (INPUT_LAST_TEXT, history_name, &reg_exp, NULL,
                     FALSE, FALSE, INPUT_COMPLETE_FILENAMES),
        QUICK_START_COLUMNS,
            QUICK_CHECKBOX (_ ("&Files only"), &files_only, NULL),
            QUICK_CHECKBOX (_ ("&Using shell patterns"), &shell_patterns, NULL),
        QUICK_NEXT_COLUMN,
            QUICK_CHECKBOX (_ ("&Case sensitive"), &case_sens, NULL),
        QUICK_STOP_COLUMNS,
        QUICK_END,
        // clang-format on
    };

    WRect r = { -1, -1, 0, 50 };

    quick_dialog_t qdlg = {
        .rect = r,
        .title = title,
        .help = help_section,
        .widgets = quick_widgets,
        .callback = NULL,
        .mouse_callback = NULL,
    };

    if (quick_dialog (&qdlg) == B_CANCEL)
        return NULL;

    if (*reg_exp == '\0')
    {
        g_free (reg_exp);
        if (str != NULL)
            *str = NULL;
        return SELECT_RESET;
    }

    search = mc_search_new (reg_exp, NULL);
    search->search_type = shell_patterns ? MC_SEARCH_T_GLOB : MC_SEARCH_T_REGEX;
    search->is_entire_line = TRUE;
    search->is_case_sensitive = case_sens;

    if (str != NULL)
        *str = reg_exp;
    else
        g_free (reg_exp);

    if (!mc_search_prepare (search))
    {
        message (D_ERROR, MSG_ERROR, _ ("Malformed regular expression"));
        mc_search_free (search);
        return SELECT_ERROR;
    }

    // result flags
    *flags = 0;
    if (case_sens)
        *flags |= SELECT_MATCH_CASE;
    if (files_only)
        *flags |= SELECT_FILES_ONLY;
    if (shell_patterns)
        *flags |= SELECT_SHELL_PATTERNS;

    return search;
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_select_unselect_files (WPanel *panel, const char *title, const char *history_name,
                             const char *help_section, gboolean do_select)
{
    mc_search_t *search;
    gboolean files_only;
    int i;

    search = panel_select_unselect_files_dialog (&panels_options.select_flags, title, history_name,
                                                 help_section, NULL);
    if (search == NULL || search == SELECT_RESET || search == SELECT_ERROR)
        return;

    files_only = (panels_options.select_flags & SELECT_FILES_ONLY) != 0;

    for (i = 0; i < panel->dir.len; i++)
    {
        if (DIR_IS_DOTDOT (panel->dir.list[i].fname->str))
            continue;
        if (S_ISDIR (panel->dir.list[i].st.st_mode) && files_only)
            continue;

        if (mc_search_run (search, panel->dir.list[i].fname->str, 0, panel->dir.list[i].fname->len,
                           NULL))
            do_file_mark (panel, i, do_select ? 1 : 0);
    }

    mc_search_free (search);
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_select_files (WPanel *panel)
{
    panel_select_unselect_files (panel, _ ("Select"), MC_HISTORY_FM_PANEL_SELECT,
                                 "[Select/Unselect Files]", TRUE);
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_unselect_files (WPanel *panel)
{
    panel_select_unselect_files (panel, _ ("Unselect"), MC_HISTORY_FM_PANEL_UNSELECT,
                                 "[Select/Unselect Files]", FALSE);
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_select_invert_files (WPanel *panel)
{
    int i;

    for (i = 0; i < panel->dir.len; i++)
    {
        file_entry_t *file = &panel->dir.list[i];

        if (!panels_options.reverse_files_only || !S_ISDIR (file->st.st_mode))
            do_file_mark (panel, i, file->f.marked ? 0 : 1);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_do_set_filter (WPanel *panel)
{
    file_filter_t ff = {
        .value = NULL,
        .handler = NULL,
        .flags = panel->filter.flags,
    };

    ff.handler = panel_select_unselect_files_dialog (
        &ff.flags, _ ("Filter"), MC_HISTORY_FM_PANEL_FILTER, "[Filter...]", &ff.value);

    if (ff.handler == NULL || ff.handler == SELECT_ERROR)
        return;

    if (ff.handler == SELECT_RESET)
        ff.handler = NULL;

    panel_set_filter (panel, &ff);
}

/* --------------------------------------------------------------------------------------------- */
/** Incremental search of a file name in the panel.
 * @param panel instance of WPanel structure
 * @param c_code key code
 */

static void
do_search (WPanel *panel, int c_code)
{
    int curr;
    int i;
    gboolean wrapped = FALSE;
    char *act;
    mc_search_t *search;
    char *reg_exp, *esc_str;
    gboolean is_found = FALSE;

    if (c_code == KEY_BACKSPACE)
    {
        if (panel->quick_search.buffer->len != 0)
        {
            act = panel->quick_search.buffer->str + panel->quick_search.buffer->len;
            str_prev_noncomb_char (&act, panel->quick_search.buffer->str);
            g_string_set_size (panel->quick_search.buffer, act - panel->quick_search.buffer->str);
        }
        panel->quick_search.chpoint = 0;
    }
    else
    {
        if (c_code != 0 && (gsize) panel->quick_search.chpoint < sizeof (panel->quick_search.ch))
        {
            panel->quick_search.ch[panel->quick_search.chpoint] = c_code;
            panel->quick_search.chpoint++;
        }

        if (panel->quick_search.chpoint > 0)
        {
            switch (str_is_valid_char (panel->quick_search.ch, panel->quick_search.chpoint))
            {
            case -2:
                return;
            case -1:
                panel->quick_search.chpoint = 0;
                return;
            default:
                g_string_append_len (panel->quick_search.buffer, panel->quick_search.ch,
                                     panel->quick_search.chpoint);
                panel->quick_search.chpoint = 0;
            }
        }
    }

    reg_exp = g_strdup_printf ("%s*", panel->quick_search.buffer->str);
    esc_str = str_escape (reg_exp, -1, ",|\\{}[]", TRUE);
    search = mc_search_new (esc_str, NULL);
    search->search_type = MC_SEARCH_T_GLOB;
    search->is_entire_line = TRUE;

    switch (panels_options.qsearch_mode)
    {
    case QSEARCH_CASE_SENSITIVE:
        search->is_case_sensitive = TRUE;
        break;
    case QSEARCH_CASE_INSENSITIVE:
        search->is_case_sensitive = FALSE;
        break;
    default:
        search->is_case_sensitive = panel->sort_info.case_sensitive;
        break;
    }

    curr = panel->current;

    for (i = panel->current; !wrapped || i != panel->current; i++)
    {
        if (i >= panel->dir.len)
        {
            i = 0;
            if (wrapped)
                break;
            wrapped = TRUE;
        }
        if (mc_search_run (search, panel->dir.list[i].fname->str, 0, panel->dir.list[i].fname->len,
                           NULL))
        {
            curr = i;
            is_found = TRUE;
            break;
        }
    }
    if (is_found)
    {
        unselect_item (panel);
        panel->current = curr;
        select_item (panel);
        widget_draw (WIDGET (panel));
    }
    else if (c_code != KEY_BACKSPACE)
    {
        act = panel->quick_search.buffer->str + panel->quick_search.buffer->len;
        str_prev_noncomb_char (&act, panel->quick_search.buffer->str);
        g_string_set_size (panel->quick_search.buffer, act - panel->quick_search.buffer->str);
    }
    mc_search_free (search);
    g_free (reg_exp);
    g_free (esc_str);
}

/* --------------------------------------------------------------------------------------------- */
/** Start new search.
 * @param panel instance of WPanel structure
 */

static void
start_search (WPanel *panel)
{
    if (panel->quick_search.active)
    {
        if (panel->current == panel->dir.len - 1)
            panel->current = 0;
        else
            move_down (panel);

        /* in case if there was no search string we need to recall
           previous string, with which we ended previous searching */
        if (panel->quick_search.buffer->len == 0)
            mc_g_string_copy (panel->quick_search.buffer, panel->quick_search.prev_buffer);

        do_search (panel, 0);
    }
    else if (panel->dir.len != 0)
    {
        panel->quick_search.active = TRUE;
        g_string_set_size (panel->quick_search.buffer, 0);
        panel->quick_search.ch[0] = '\0';
        panel->quick_search.chpoint = 0;
        display_mini_info (panel);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
stop_search (WPanel *panel)
{
    if (!panel->quick_search.active)
        return;

    panel->quick_search.active = FALSE;

    /* if user overrdied search string, we need to store it
       to the quick_search.prev_buffer */
    if (panel->quick_search.buffer->len != 0)
        mc_g_string_copy (panel->quick_search.prev_buffer, panel->quick_search.buffer);

    display_mini_info (panel);
}

/* --------------------------------------------------------------------------------------------- */
/** Return TRUE if the Enter key has been processed, FALSE otherwise */

static gboolean
do_enter_on_file_entry (WPanel *panel, const file_entry_t *fe)
{
    const char *fname = fe->fname->str;
    GString *fname_quoted;
    vfs_path_t *full_name_vpath;
    gboolean ok;

    /*
     * Directory or link to directory - change directory.
     * Try the same for the entries on which mc_lstat() has failed.
     */
    if (S_ISDIR (fe->st.st_mode) || link_isdir (fe) || (fe->st.st_mode == 0))
    {
        vfs_path_t *fname_vpath;

        fname_vpath = vfs_path_from_str (fname);
        if (!panel_cd (panel, fname_vpath, cd_exact))
            cd_error_message (fname);
        vfs_path_free (fname_vpath, TRUE);
        return TRUE;
    }

    full_name_vpath = vfs_path_append_new (panel->cwd_vpath, fname, (char *) NULL);

    // Try associated command
    ok = regex_command (full_name_vpath, "Open") != 0;
    vfs_path_free (full_name_vpath, TRUE);
    if (ok)
        return TRUE;

    // Check if the file is executable
    full_name_vpath = vfs_path_append_new (panel->cwd_vpath, fname, (char *) NULL);
    ok = (is_exe (fe->st.st_mode) && if_link_is_exe (full_name_vpath, fe));
    vfs_path_free (full_name_vpath, TRUE);
    if (!ok)
        return FALSE;

    if (confirm_execute
        && query_dialog (PACKAGE_NAME, _ ("Do you really want to execute?"), D_NORMAL, 2,
                         _ ("&Yes"), _ ("&No"))
            != 0)
        return TRUE;

    if (!vfs_current_is_local ())
    {
        int ret;
        vfs_path_t *tmp_vpath;

        tmp_vpath = vfs_path_append_new (vfs_get_raw_current_dir (), fname, (char *) NULL);
        ret = mc_setctl (tmp_vpath, VFS_SETCTL_RUN, NULL);
        vfs_path_free (tmp_vpath, TRUE);
        // We took action only if the dialog was shown or the execution was successful
        return confirm_execute || (ret == 0);
    }

    fname_quoted = name_quote (fname, FALSE);
    if (fname_quoted != NULL)
    {
        char *cmd;

        cmd = g_strconcat ("." PATH_SEP_STR, fname_quoted->str, (char *) NULL);
        g_string_free (fname_quoted, TRUE);

        shell_execute (cmd, 0);
        g_free (cmd);
    }

    mc_global.source_codepage = default_source_codepage;

    return TRUE;
}

/* --------------------------------------------------------------------------------------------- */

static inline gboolean
do_enter (WPanel *panel)
{
    const file_entry_t *fe;

    fe = panel_current_entry (panel);

    return (fe == NULL ? FALSE : do_enter_on_file_entry (panel, fe));
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_cycle_listing_format (WPanel *panel)
{
    panel->list_format = (panel->list_format + 1) % LIST_FORMATS;

    if (set_panel_formats (panel) == 0)
        do_refresh ();
}

/* --------------------------------------------------------------------------------------------- */

static void
chdir_other_panel (WPanel *panel)
{
    const file_entry_t *entry;
    vfs_path_t *new_dir_vpath;
    const char *curr_entry = NULL;
    WPanel *p;

    entry = panel_current_entry (panel);
    if (entry == NULL)
        return;

    if (get_other_type () != view_listing)
        create_panel (get_other_index (), view_listing);

    if (S_ISDIR (entry->st.st_mode) || link_isdir (entry))
        new_dir_vpath = vfs_path_append_new (panel->cwd_vpath, entry->fname->str, (char *) NULL);
    else
    {
        new_dir_vpath = vfs_path_append_new (panel->cwd_vpath, "..", (char *) NULL);
        curr_entry = strrchr (vfs_path_get_last_path_str (panel->cwd_vpath), PATH_SEP);
    }

    p = change_panel ();
    panel_cd (p, new_dir_vpath, cd_exact);
    vfs_path_free (new_dir_vpath, TRUE);

    if (curr_entry != NULL)
        panel_set_current_by_name (p, curr_entry);
    (void) change_panel ();

    move_down (panel);
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Make the current directory of the current panel also the current
 * directory of the other panel.  Put the other panel to the listing
 * mode if needed.  If the current panel is panelized, the other panel
 * doesn't become panelized.
 */

static void
panel_sync_other (const WPanel *panel)
{
    if (get_other_type () != view_listing)
        create_panel (get_other_index (), view_listing);

    panel_do_cd (other_panel, panel->cwd_vpath, cd_exact);

    // try to set current filename on the other panel
    if (!panel->is_panelized)
    {
        const file_entry_t *fe;

        fe = panel_current_entry (panel);
        if (fe != NULL)
            panel_set_current_by_name (other_panel, fe->fname->str);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
chdir_to_readlink (WPanel *panel)
{
    const file_entry_t *fe;
    vfs_path_t *new_dir_vpath;
    char buffer[MC_MAXPATHLEN];
    int i;
    struct stat st;
    vfs_path_t *panel_fname_vpath;
    gboolean ok;
    WPanel *cpanel;

    if (get_other_type () != view_listing)
        return;

    fe = panel_current_entry (panel);

    if (fe == NULL || !S_ISLNK (fe->st.st_mode))
        return;

    i = readlink (fe->fname->str, buffer, MC_MAXPATHLEN - 1);
    if (i < 0)
        return;

    panel_fname_vpath = vfs_path_from_str (fe->fname->str);
    ok = (mc_stat (panel_fname_vpath, &st) >= 0);
    vfs_path_free (panel_fname_vpath, TRUE);
    if (!ok)
        return;

    buffer[i] = '\0';
    if (!S_ISDIR (st.st_mode))
    {
        char *p;

        p = strrchr (buffer, PATH_SEP);
        if (p != NULL && p[1] == '\0')
        {
            *p = '\0';
            p = strrchr (buffer, PATH_SEP);
        }
        if (p == NULL)
            return;

        p[1] = '\0';
    }
    if (IS_PATH_SEP (*buffer))
        new_dir_vpath = vfs_path_from_str (buffer);
    else
        new_dir_vpath = vfs_path_append_new (panel->cwd_vpath, buffer, (char *) NULL);

    cpanel = change_panel ();
    panel_cd (cpanel, new_dir_vpath, cd_exact);
    vfs_path_free (new_dir_vpath, TRUE);
    (void) change_panel ();

    move_down (panel);
}

/* --------------------------------------------------------------------------------------------- */
/**
   function return 0 if not found and REAL_INDEX+1 if found
 */

static gsize
panel_get_format_field_index_by_name (const WPanel *panel, const char *name)
{
    GSList *format;
    gsize lc_index;

    for (lc_index = 1, format = panel->format;
         format != NULL && strcmp (((format_item_t *) format->data)->title, name) != 0;
         format = g_slist_next (format), lc_index++)
        ;

    if (format == NULL)
        lc_index = 0;

    return lc_index;
}

/* --------------------------------------------------------------------------------------------- */

static const panel_field_t *
panel_get_sortable_field_by_format (const WPanel *panel, gsize lc_index)
{
    const panel_field_t *pfield;
    const format_item_t *format;

    format = (const format_item_t *) g_slist_nth_data (panel->format, lc_index);
    if (format == NULL)
        return NULL;

    pfield = panel_get_field_by_title (format->title);
    if (pfield == NULL)
        return NULL;
    if (pfield->sort_routine == NULL)
        return NULL;
    return pfield;
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_toggle_sort_order_prev (WPanel *panel)
{
    gsize lc_index, i;
    const char *title;
    const panel_field_t *pfield = NULL;

    title = panel_get_title_without_hotkey (panel->sort_field->title_hotkey);
    lc_index = panel_get_format_field_index_by_name (panel, title);

    if (lc_index > 1)
    {
        // search for prev sortable column in panel format
        for (i = lc_index - 1;
             i != 0 && (pfield = panel_get_sortable_field_by_format (panel, i - 1)) == NULL; i--)
            ;
    }

    if (pfield == NULL)
    {
        // Sortable field not found. Try to search in each array
        for (i = g_slist_length (panel->format);
             i != 0 && (pfield = panel_get_sortable_field_by_format (panel, i - 1)) == NULL; i--)
            ;
    }

    if (pfield != NULL)
    {
        panel->sort_field = pfield;
        panel_set_sort_order (panel, pfield);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_toggle_sort_order_next (WPanel *panel)
{
    gsize lc_index, i;
    const panel_field_t *pfield = NULL;
    gsize format_field_count;
    const char *title;

    format_field_count = g_slist_length (panel->format);
    title = panel_get_title_without_hotkey (panel->sort_field->title_hotkey);
    lc_index = panel_get_format_field_index_by_name (panel, title);

    if (lc_index != 0 && lc_index != format_field_count)
    {
        // search for prev sortable column in panel format
        for (i = lc_index; i != format_field_count
             && (pfield = panel_get_sortable_field_by_format (panel, i)) == NULL;
             i++)
            ;
    }

    if (pfield == NULL)
    {
        // Sortable field not found. Try to search in each array
        for (i = 0; i != format_field_count
             && (pfield = panel_get_sortable_field_by_format (panel, i)) == NULL;
             i++)
            ;
    }

    if (pfield != NULL)
    {
        panel->sort_field = pfield;
        panel_set_sort_order (panel, pfield);
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_select_sort_order (WPanel *panel)
{
    const panel_field_t *sort_order;

    sort_order = sort_box (&panel->sort_info, panel->sort_field);
    if (sort_order != NULL)
    {
        panel->sort_field = sort_order;
        panel_set_sort_order (panel, sort_order);
    }
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Scroll long filename to left
 *
 * @param panel object
 */

static void
panel_content_scroll_left (WPanel *panel)
{
    if (panel->content_shift != 0)
    {
        if (panel->content_shift > panel->max_shift)
            panel->content_shift = panel->max_shift;

        panel->content_shift--;
        show_dir (panel);
        paint_dir (panel);
    }
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Scroll long filename to right
 *
 * @param panel object
 */

static void
panel_content_scroll_right (WPanel *panel)
{
    if (panel->content_shift == 0 || panel->content_shift < panel->max_shift)
    {
        panel->content_shift++;
        show_dir (panel);
        paint_dir (panel);
    }
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Scroll long filename to home
 *
 * @param panel the pointer to the panel on which we operate
 */

static void
panel_content_scroll_home (WPanel *panel)
{
    panel->content_shift = 0;
    show_dir (panel);
    paint_dir (panel);
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Scroll long filename to end
 *
 * @param panel the pointer to the panel on which we operate
 */

static void
panel_content_scroll_end (WPanel *panel)
{
    // set content_shift to the maximum possible value
    panel->content_shift = UINT_MAX;

    show_dir (panel);
    paint_dir (panel);

    // correct content shift after UINT_MAX
    if (panel->content_shift > panel->max_shift)
        panel->content_shift = panel->max_shift;
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_set_sort_type_by_id (WPanel *panel, const char *name)
{
    if (strcmp (panel->sort_field->id, name) == 0)
        panel->sort_info.reverse = !panel->sort_info.reverse;
    else
    {
        const panel_field_t *sort_order;

        sort_order = panel_get_field_by_id (name);
        if (sort_order == NULL)
            return;

        panel->sort_field = sort_order;
    }

    panel_set_sort_order (panel, panel->sort_field);
}

/* --------------------------------------------------------------------------------------------- */
/**
 *  If we moved to the parent directory move the 'current' pointer to
 *  the old directory name; If we leave VFS dir, remove FS specificator.
 *
 *  You do _NOT_ want to add any vfs aware code here. <pavel@ucw.cz>
 */

static const char *
get_parent_dir_name (const vfs_path_t *cwd_vpath, const vfs_path_t *lwd_vpath)
{
    size_t llen, clen;
    const char *p, *lwd;

    llen = vfs_path_len (lwd_vpath);
    clen = vfs_path_len (cwd_vpath);

    if (llen <= clen)
        return NULL;

    lwd = vfs_path_as_str (lwd_vpath);

    p = g_strrstr (lwd, VFS_PATH_URL_DELIMITER);

    if (p == NULL)
    {
        const char *cwd;

        cwd = vfs_path_as_str (cwd_vpath);

        p = strrchr (lwd, PATH_SEP);

        if (p != NULL && strncmp (cwd, lwd, (size_t) (p - lwd)) == 0
            && (clen == (size_t) (p - lwd) || (p == lwd && IS_PATH_SEP (cwd[0]) && cwd[1] == '\0')))
            return (p + 1);

        return NULL;
    }

    // skip VFS prefix
    while (--p > lwd && !IS_PATH_SEP (*p))
        ;
    // get last component
    while (--p > lwd && !IS_PATH_SEP (*p))
        ;

    // return last component
    return (p != lwd || IS_PATH_SEP (*p)) ? p + 1 : p;
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Changes the current directory of the panel.
 * Don't record change in the directory history.
 */

static gboolean
panel_do_cd_int (WPanel *panel, const vfs_path_t *new_dir_vpath, enum cd_enum cd_type)
{
    vfs_path_t *olddir_vpath;

    // Convert *new_path to a suitable pathname, handle ~user
    if (cd_type == cd_parse_command)
    {
        const vfs_path_element_t *element;

        element = vfs_path_get_by_index (new_dir_vpath, 0);
        if (strcmp (element->path, "-") == 0)
            new_dir_vpath = panel->lwd_vpath;
    }

    if (mc_chdir (new_dir_vpath) == -1)
        return FALSE;

    // Success: save previous directory, shutdown status of previous dir
    olddir_vpath = vfs_path_clone (panel->cwd_vpath);
    panel_set_lwd (panel, panel->cwd_vpath);
    input_complete_free (the_cmdline);

    vfs_path_free (panel->cwd_vpath, TRUE);
    vfs_setup_cwd ();
    panel->cwd_vpath = vfs_path_clone (vfs_get_raw_current_dir ());

    vfs_release_path (olddir_vpath);

#ifdef ENABLE_SUBSHELL
    subshell_chdir (panel->cwd_vpath);
#endif

    // Reload current panel
    panel_clean_dir (panel);

    if (!dir_list_load (&panel->dir, panel->cwd_vpath, panel->sort_field->sort_routine,
                        &panel->sort_info, &panel->filter))
        message (D_ERROR, MSG_ERROR, _ ("Cannot read directory contents"));

    if (panel->dir.len == 0)
        panel_set_current (panel, -1);

    panel_set_current_by_name (panel, get_parent_dir_name (panel->cwd_vpath, olddir_vpath));

    load_hint (FALSE);
    panel->dirty = TRUE;
    update_xterm_title_path ();
    update_terminal_cwd ();

    vfs_path_free (olddir_vpath, TRUE);

    return TRUE;
}

/* --------------------------------------------------------------------------------------------- */

static void
directory_history_next (WPanel *panel)
{
    gboolean ok;

    do
    {
        GList *next;

        ok = TRUE;
        next = g_list_next (panel->dir_history.current);
        if (next != NULL)
        {
            vfs_path_t *data_vpath;

            data_vpath = vfs_path_from_str ((char *) next->data);
            ok = panel_do_cd_int (panel, data_vpath, cd_exact);
            vfs_path_free (data_vpath, TRUE);
            panel->dir_history.current = next;
        }
        // skip directories that present in history but absent in file system
    }
    while (!ok);
}

/* --------------------------------------------------------------------------------------------- */

static void
directory_history_prev (WPanel *panel)
{
    gboolean ok;

    do
    {
        GList *prev;

        ok = TRUE;
        prev = g_list_previous (panel->dir_history.current);
        if (prev != NULL)
        {
            vfs_path_t *data_vpath;

            data_vpath = vfs_path_from_str ((char *) prev->data);
            ok = panel_do_cd_int (panel, data_vpath, cd_exact);
            vfs_path_free (data_vpath, TRUE);
            panel->dir_history.current = prev;
        }
        // skip directories that present in history but absent in file system
    }
    while (!ok);
}

/* --------------------------------------------------------------------------------------------- */

static void
directory_history_list (WPanel *panel)
{
    history_descriptor_t hd;
    gboolean ok = FALSE;
    size_t pos;

    pos = g_list_position (panel->dir_history.current, panel->dir_history.list);

    history_descriptor_init (&hd, WIDGET (panel)->rect.y, WIDGET (panel)->rect.x,
                             panel->dir_history.list, (int) pos);
    history_show (&hd);

    panel->dir_history.list = hd.list;
    if (hd.text != NULL)
    {
        vfs_path_t *s_vpath;

        s_vpath = vfs_path_from_str (hd.text);
        ok = panel_do_cd (panel, s_vpath, cd_exact);
        if (ok)
        {
            // in case of history of other panel, restore current path of VFS
            if (panel != current_panel)
                panel_do_cd_int (current_panel, current_panel->cwd_vpath, cd_exact);
        }
        else
            cd_error_message (hd.text);
        vfs_path_free (s_vpath, TRUE);
        g_free (hd.text);
    }

    if (!ok)
    {
        /* Since history is fully modified in history_show(), panel->dir_history actually
         * points to the invalid place. Try restore current position here. */

        size_t i;

        panel->dir_history.current = panel->dir_history.list;

        for (i = 0; i < pos; i++)
        {
            GList *prev;

            prev = g_list_previous (panel->dir_history.current);
            if (prev == NULL)
                break;

            panel->dir_history.current = prev;
        }
    }
}

/* --------------------------------------------------------------------------------------------- */

static cb_ret_t
panel_execute_cmd (WPanel *panel, long command)
{
    int res = MSG_HANDLED;

    if (command != CK_Search)
        stop_search (panel);

    switch (command)
    {
    case CK_Up:
    case CK_Down:
    case CK_Left:
    case CK_Right:
    case CK_Bottom:
    case CK_Top:
    case CK_PageDown:
    case CK_PageUp:
        // reset state of marks flag
        state_mark = -1;
        break;
    default:
        break;
    }

    switch (command)
    {
    case CK_CycleListingFormat:
        panel_cycle_listing_format (panel);
        break;
    case CK_PanelOtherCd:
        chdir_other_panel (panel);
        break;
    case CK_PanelOtherCdLink:
        chdir_to_readlink (panel);
        break;
    case CK_CopySingle:
        copy_cmd_local (panel);
        break;
    case CK_DeleteSingle:
        delete_cmd_local (panel);
        break;
    case CK_Enter:
        do_enter (panel);
        break;
    case CK_ViewRaw:
        view_raw_cmd (panel);
        break;
    case CK_EditNew:
        edit_cmd_new ();
        break;
    case CK_MoveSingle:
        rename_cmd_local (panel);
        break;
    case CK_SelectInvert:
        panel_select_invert_files (panel);
        break;
    case CK_Select:
        panel_select_files (panel);
        break;
    case CK_SelectExt:
        panel_select_ext_cmd (panel);
        break;
    case CK_Unselect:
        panel_unselect_files (panel);
        break;
    case CK_Filter:
        panel_do_set_filter (panel);
        break;
    case CK_PageDown:
        next_page (panel);
        break;
    case CK_PageUp:
        prev_page (panel);
        break;
    case CK_CdChild:
        goto_child_dir (panel);
        break;
    case CK_CdParent:
        goto_parent_dir (panel);
        break;
    case CK_History:
        directory_history_list (panel);
        break;
    case CK_HistoryNext:
        directory_history_next (panel);
        break;
    case CK_HistoryPrev:
        directory_history_prev (panel);
        break;
    case CK_BottomOnScreen:
        goto_bottom_file (panel);
        break;
    case CK_MiddleOnScreen:
        goto_middle_file (panel);
        break;
    case CK_TopOnScreen:
        goto_top_file (panel);
        break;
    case CK_Mark:
        mark_file (panel);
        break;
    case CK_MarkUp:
        mark_file_up (panel);
        break;
    case CK_MarkDown:
        mark_file_down (panel);
        break;
    case CK_MarkLeft:
        mark_file_left (panel);
        break;
    case CK_MarkRight:
        mark_file_right (panel);
        break;
    case CK_CdParentSmart:
        res = force_maybe_cd (panel);
        break;
    case CK_Up:
        move_up (panel);
        break;
    case CK_Down:
        move_down (panel);
        break;
    case CK_Left:
        res = move_left (panel);
        break;
    case CK_Right:
        res = move_right (panel);
        break;
    case CK_Bottom:
        move_end (panel);
        break;
    case CK_Top:
        move_home (panel);
        break;
    case CK_SelectCodepage:
        panel_change_encoding (panel);
        break;
    case CK_ScrollLeft:
        panel_content_scroll_left (panel);
        break;
    case CK_ScrollRight:
        panel_content_scroll_right (panel);
        break;
    case CK_ScrollHome:
        panel_content_scroll_home (panel);
        break;
    case CK_ScrollEnd:
        panel_content_scroll_end (panel);
        break;
    case CK_Search:
        start_search (panel);
        break;
    case CK_SearchStop:
        break;
    case CK_PanelOtherSync:
        panel_sync_other (panel);
        break;
    case CK_Sort:
        panel_select_sort_order (panel);
        break;
    case CK_SortPrev:
        panel_toggle_sort_order_prev (panel);
        break;
    case CK_SortNext:
        panel_toggle_sort_order_next (panel);
        break;
    case CK_SortReverse:
        panel->sort_info.reverse = !panel->sort_info.reverse;
        panel_set_sort_order (panel, panel->sort_field);
        break;
    case CK_SortByName:
        panel_set_sort_type_by_id (panel, "name");
        break;
    case CK_SortByVersion:
        panel_set_sort_type_by_id (panel, "version");
        break;
    case CK_SortByExt:
        panel_set_sort_type_by_id (panel, "extension");
        break;
    case CK_SortBySize:
        panel_set_sort_type_by_id (panel, "size");
        break;
    case CK_SortByMTime:
        panel_set_sort_type_by_id (panel, "mtime");
        break;
    default:
        res = MSG_NOT_HANDLED;
        break;
    }

    return res;
}

/* --------------------------------------------------------------------------------------------- */

static cb_ret_t
panel_key (WPanel *panel, int key)
{
    long command;

    if (is_abort_char (key))
    {
        stop_search (panel);
        return MSG_HANDLED;
    }

    if (panel->quick_search.active && ((key >= ' ' && key <= 255) || key == KEY_BACKSPACE))
    {
        do_search (panel, key);
        return MSG_HANDLED;
    }

    /* Playback hotkeys take precedence while a video preview is playing. */
    if (preview_key (key))
        return MSG_HANDLED;

    command = widget_lookup_key (WIDGET (panel), key);
    if (command != CK_IgnoreKey)
        return panel_execute_cmd (panel, command);

    if (!mc_global.cmdline_visible && ((key >= ' ' && key <= 255) || key == KEY_BACKSPACE))
    {
        start_search (panel);
        do_search (panel, key);
        return MSG_HANDLED;
    }

    return MSG_NOT_HANDLED;
}

/* --------------------------------------------------------------------------------------------- */
/*** preview support *****************************************************************************/
/* --------------------------------------------------------------------------------------------- */

static char *preview_cached_path = NULL;
static char *preview_cached_data = NULL;
static int preview_cached_kind = 0;  // 0 none, 1 image, 2 text
static int preview_cached_lines = 0;
static int preview_cached_width = 0;
static int preview_cached_height = 0;

/* Bumped whenever the cached preview changes; the image is only written to
 * the terminal again when it differs from what was last drawn. */
static guint preview_generation = 0;
static guint preview_drawn_generation = (guint) -1;

/* Debounce preview generation while the selection is moving fast (e.g. holding
 * the down arrow): only regenerate once the selection has settled. */
#define PREVIEW_SELECTION_DELAY_US (500 * 1000)

static char *preview_pending_path = NULL;
static gint64 preview_pending_time = 0;

gboolean preview_enabled = TRUE;

static gboolean preview_animating = FALSE;
static gboolean preview_overlay_active = FALSE;
static gboolean preview_hidden = FALSE;  /* temporarily suppressed (e.g. modal dialogs) */
static gboolean preview_fullscreen = FALSE;
static WButtonBar *preview_fs_bar = NULL;  /* viewer-style menu bar in fullscreen */
static gboolean preview_video_paused = FALSE;
static int preview_video_step = 0;  /* frames still allowed while paused (after a seek) */
static gint64 preview_last_frame_time = 0;
static double preview_video_duration = 0.0;
static double preview_video_current_ts = 0.0;
static double preview_video_speed = 1.0;
static double preview_video_frame_duration = 1.0 / 3.0;
static double preview_video_stream_fps = 3.0;  /* requested stream rate */
static double preview_video_bitrate = 0.0;
static double preview_audio_bitrate = 0.0;
static char preview_video_codec[32] = "";
static char preview_audio_codec[32] = "";
static int preview_hint_frames = 0;  /* frames left to show the hotkey hint */

/* Measured rate of frames actually drawn in the preview pane. */
static guint preview_fps_frames = 0;
static gint64 preview_fps_window_start = 0;
static double preview_fps_value = 0.0;

#define PREVIEW_VIDEO_FPS 3.0
#define PREVIEW_VIDEO_SPEED_STEP 0.5
#define PREVIEW_VIDEO_SPEED_MIN 0.5
#define PREVIEW_VIDEO_BAR_MIN 12
#define PREVIEW_VIDEO_HINT "Space:play [ ]:5% < >:frame +/-:speed Home/End s:save r:rename"
/* Give up on a stream that stops producing data for this long. */
#define PREVIEW_VIDEO_STALL_US (5 * G_USEC_PER_SEC)

static FILE *preview_video_stream = NULL;
static pid_t preview_video_pid = -1;
static int preview_video_read_fd = -1;
static int preview_video_stream_w = 0;
static int preview_video_stream_h = 0;
static int preview_video_stream_frame_bytes = 0;
static gboolean preview_video_stream_failed = FALSE;
static int preview_video_frame_fd = -1;
static guchar *preview_video_frame_buf = NULL;
/* Bytes of the next frame already read from the stream. The read is done in
 * non-blocking steps from the idle hook, so a slow ffmpeg never freezes the UI. */
static size_t preview_video_frame_fill = 0;
static gint64 preview_video_last_data_time = 0;
static char *preview_video_frame_path = NULL;
static char *preview_video_duration_path = NULL;

static int sixel_supported_cache = -1;
static char *sixel_support_reason = NULL;

gboolean
panel_sixel_is_supported (void)
{
    return sixel_supported_cache > 0;
}

static void
sixel_set_reason (const char *reason)
{
    g_free (sixel_support_reason);
    sixel_support_reason = g_strdup (reason);
}

static char *
sixel_sanitize_response (const char *buf, size_t len)
{
    GString *s = g_string_new ("");
    size_t i;

    for (i = 0; i < len && s->len < 200; i++)
    {
        unsigned char c = (unsigned char) buf[i];

        if (c == '\033')
            g_string_append (s, "ESC");
        else if (c == '\\')
            g_string_append (s, "\\\\");
        else if (c >= 32 && c < 127)
            g_string_append_c (s, (char) c);
        else
            g_string_append_printf (s, "\\x%02X", c);
    }

    if (i < len)
        g_string_append (s, "...");

    return g_string_free (s, FALSE);
}

void
panel_detect_sixel_support (void)
{
    const char *term;
    const char *tmux;
    const char *force;

    if (sixel_supported_cache != -1)
        return;

    force = getenv ("MSEE_SIXEL");
    if (force != NULL)
    {
        if (strcmp (force, "1") == 0 || g_ascii_strcasecmp (force, "yes") == 0
            || g_ascii_strcasecmp (force, "on") == 0)
        {
            sixel_supported_cache = 1;
            sixel_set_reason ("Forced on by MSEE_SIXEL environment variable");
            return;
        }
        if (strcmp (force, "0") == 0 || g_ascii_strcasecmp (force, "no") == 0
            || g_ascii_strcasecmp (force, "off") == 0)
        {
            sixel_supported_cache = 0;
            sixel_set_reason ("Forced off by MSEE_SIXEL environment variable");
            return;
        }
    }

    term = getenv ("TERM");
    tmux = getenv ("TMUX");

    /* tmux/screen are unreliable for sixel passthrough */
    if (tmux != NULL && tmux[0] != '\0')
    {
        sixel_supported_cache = 0;
        sixel_set_reason ("TMUX environment variable is set (sixel passthrough in tmux/screen is unreliable)");
        return;
    }
    if (term != NULL && (strstr (term, "screen") != NULL || strstr (term, "tmux") != NULL))
    {
        char buf[256];
        g_snprintf (buf, sizeof (buf),
                    "TERM='%s' indicates screen/tmux (sixel passthrough is unreliable)", term);
        sixel_supported_cache = 0;
        sixel_set_reason (buf);
        return;
    }

    sixel_supported_cache = 0;
    {
        int tty_fd = open ("/dev/tty", O_RDWR | O_NOCTTY);

        if (tty_fd < 0)
        {
            sixel_set_reason ("Could not open /dev/tty to query terminal capabilities (DA1)");
        }
        else
        {
            struct termios oldt;
            struct termios raw;
            gboolean have_tattr = (tcgetattr (tty_fd, &oldt) == 0);
            ssize_t wr = -1;

            if (have_tattr)
            {
                raw = oldt;
                raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO);
                raw.c_cc[VMIN] = 0;
                raw.c_cc[VTIME] = 0;
                (void) tcsetattr (tty_fd, TCSANOW, &raw);
            }

            /* DA1 (Primary Device Attributes) query: ESC [ c */
            wr = write (tty_fd, "\033[c", 3);
            if (wr != 3)
                wr = write (STDOUT_FILENO, "\033[c", 3);

            if (wr != 3)
            {
                sixel_set_reason ("Could not send DA1 terminal capability query (ESC[c])");
            }
            else
            {
                char buf[256];
                size_t len = 0;
                int timeout_ms = 400;
                gboolean got_response = FALSE;
                gboolean saw_da1 = FALSE;
                gboolean got_da1 = FALSE;

                while (len < sizeof (buf) - 1 && timeout_ms > 0 && !got_da1)
                {
                    struct pollfd pfd;
                    int pr;

                    pfd.fd = tty_fd;
                    pfd.events = POLLIN;
                    pfd.revents = 0;

                    pr = poll (&pfd, 1, 50);
                    if (pr < 0)
                    {
                        if (errno == EINTR)
                            continue;
                        break;
                    }
                    if (pr == 0)
                    {
                        timeout_ms -= 50;
                        continue;
                    }

                    if ((pfd.revents & POLLIN) != 0)
                    {
                        ssize_t n = read (tty_fd, buf + len, sizeof (buf) - 1 - len);

                        if (n > 0)
                        {
                            const char *p;

                            len += (size_t) n;
                            buf[len] = '\0';
                            got_response = TRUE;

                            /* Look for a complete DA1 response: ESC [ ? ... c
                             * (ignore other responses like secondary DA ESC [ > ... c). */
                            for (p = buf; *p != '\0'; p++)
                            {
                                if (p[0] == '\033' && p[1] == '[' && p[2] == '?')
                                {
                                    const char *q = p + 3;

                                    saw_da1 = TRUE;
                                    while (*q != '\0' && *q != 'c')
                                        q++;

                                    if (*q == 'c')
                                    {
                                        got_da1 = TRUE;
                                        break;
                                    }
                                }
                            }
                        }
                        else if (n == 0)
                            break;
                        else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                            break;
                    }
                    else if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
                        break;

                    timeout_ms -= 50;
                    if (timeout_ms < 0)
                        timeout_ms = 0;
                }

                buf[len] = '\0';

                /* Parse DA1 response: ESC [ ? Ps1 ; Ps2 ; ... c
                 * Sixel support is indicated by attribute 4. */
                {
                    const char *p = buf;

                    saw_da1 = FALSE;
                    while (*p != '\0')
                    {
                        if (*p == '\033' && p[1] == '[' && p[2] == '?')
                        {
                            const char *q = p + 3;
                            gboolean complete = FALSE;

                            while (*q != '\0')
                            {
                                if (*q == 'c')
                                {
                                    complete = TRUE;
                                    break;
                                }
                                q++;
                            }

                            if (complete)
                            {
                                saw_da1 = TRUE;
                                p += 3;
                                while (*p != '\0' && *p != 'c')
                                {
                                    if (*p >= '0' && *p <= '9')
                                    {
                                        char *endp = NULL;
                                        long v = strtol (p, &endp, 10);

                                        if (v == 4)
                                        {
                                            sixel_supported_cache = 1;
                                            break;
                                        }
                                        p = endp;
                                    }
                                    else
                                        p++;
                                }
                                if (sixel_supported_cache == 1)
                                    break;
                            }
                        }
                        p++;
                    }

                    if (sixel_supported_cache != 1)
                    {
                        char *san = sixel_sanitize_response (buf, len);
                        char msg[512];

                        if (!got_response)
                            g_snprintf (msg, sizeof (msg),
                                        "No response to DA1 terminal capability query (ESC[c]); TERM=%s",
                                        term != NULL ? term : "(unset)");
                        else if (saw_da1)
                            g_snprintf (msg, sizeof (msg),
                                        "DA1 response did not advertise sixel support (missing attribute 4); response=%s",
                                        san[0] != '\0' ? san : "(empty)");
                        else
                            g_snprintf (msg, sizeof (msg),
                                        "Unexpected/no primary DA1 response while querying capabilities; response=%s",
                                        san[0] != '\0' ? san : "(empty)");

                        sixel_set_reason (msg);
                        g_free (san);
                    }
                }
            }

            if (have_tattr)
                (void) tcsetattr (tty_fd, TCSANOW, &oldt);

            close (tty_fd);
        }
    }

    /* Fallbacks for terminals that support sixel but may not answer DA1 as expected. */
    if (sixel_supported_cache == 0)
    {
        const char *wt = getenv ("WT_SESSION");
        const char *term_program = getenv ("TERM_PROGRAM");
        const char *mlterm = getenv ("MLTERM");
        const char *wezterm = getenv ("WEZTERM_EXECUTABLE");
        const char *konsole = getenv ("KONSOLE_VERSION");
        const char *domterm = getenv ("DOMTERM");
        const char *iterm = getenv ("LC_TERMINAL");
        const char *mintty = getenv ("MINTTY_SHORTCUT");

        if ((wt != NULL && wt[0] != '\0')
            || (mlterm != NULL && mlterm[0] != '\0')
            || (wezterm != NULL && wezterm[0] != '\0')
            || (domterm != NULL && domterm[0] != '\0')
            || (konsole != NULL && konsole[0] != '\0')
            || (mintty != NULL && mintty[0] != '\0')
            || (iterm != NULL && g_ascii_strcasecmp (iterm, "iTerm2") == 0)
            || (term_program != NULL
                && (g_ascii_strcasecmp (term_program, "WezTerm") == 0
                    || g_ascii_strcasecmp (term_program, "iTerm.app") == 0
                    || g_ascii_strcasecmp (term_program, "mintty") == 0
                    || g_ascii_strcasecmp (term_program, "rio") == 0
                    || g_ascii_strcasecmp (term_program, "contour") == 0))
            || (term != NULL
                && (strstr (term, "mlterm") != NULL || strstr (term, "foot") != NULL
                    || strstr (term, "wezterm") != NULL || strstr (term, "contour") != NULL
                    || strstr (term, "yaft") != NULL || strstr (term, "sixel") != NULL
                    || strstr (term, "mintty") != NULL || strstr (term, "rio") != NULL)))
        {
            sixel_supported_cache = 1;
            g_free (sixel_support_reason);
            sixel_support_reason = NULL;
        }
    }
}

static gboolean preview_has (const char *name);

void
panel_show_sixel_notice_if_needed (void)
{
    static gboolean shown = FALSE;
    GString *msg;
    gboolean missing = FALSE;

    if (shown)
        return;
    shown = TRUE;

    if (panel_sixel_is_supported ())
        return;

    msg = g_string_new ("");
    g_string_append (msg, "Sixel graphics preview is not available.\n\nReason:\n- ");
    g_string_append (msg, sixel_support_reason != NULL ? sixel_support_reason : "Unknown");

    g_string_append (msg, "\n\nMissing preview tools:");
    if (!preview_has ("ffmpeg"))
    {
        g_string_append (msg, "\n- ffmpeg (video thumbnails/animation)");
        missing = TRUE;
    }
    if (!preview_has ("ffprobe"))
    {
        g_string_append (msg, "\n- ffprobe (media metadata)");
        missing = TRUE;
    }
    if (!preview_has ("convert"))
    {
        g_string_append (msg, "\n- convert (ImageMagick, image/sixel rendering)");
        missing = TRUE;
    }
    if (!preview_has ("chafa"))
    {
        g_string_append (msg, "\n- chafa (terminal image fallback/tooling)");
        missing = TRUE;
    }
    if (!missing)
        g_string_append (msg, "\n- (none detected)");

    g_string_append (msg,
                     "\n\nImage/video preview requires a sixel-capable terminal and the needed tools.");

    message (D_NORMAL, _ ("Sixel support"), "%s", msg->str);
    g_string_free (msg, TRUE);
}

static gboolean
terminal_supports_sixel (void)
{
    if (sixel_supported_cache == -1)
        panel_detect_sixel_support ();
    return sixel_supported_cache > 0;
}

/* Cell size in pixels as reported by the terminal (CSI 16t / CSI 14t). */
static int terminal_cell_w = 0;
static int terminal_cell_h = 0;

/* Parse an XTWINOPS reply of the form ESC [ <code> ; <height> ; <width> t. */
static gboolean
preview_parse_winops_reply (const char *buf, int code, int *px_w, int *px_h)
{
    const char *p;

    for (p = buf; *p != '\0'; p++)
    {
        char *endp = NULL;
        long reply_code;
        long h;
        long w;

        if (p[0] != '\033' || p[1] != '[')
            continue;

        reply_code = strtol (p + 2, &endp, 10);
        if (endp == NULL || *endp != ';')
            continue;
        h = strtol (endp + 1, &endp, 10);
        if (endp == NULL || *endp != ';')
            continue;
        w = strtol (endp + 1, &endp, 10);
        if (endp == NULL || *endp != 't')
            continue;

        if (reply_code == code && h > 0 && w > 0)
        {
            *px_h = (int) h;
            *px_w = (int) w;
            return TRUE;
        }
    }

    return FALSE;
}

/* Send one XTWINOPS query and wait briefly for the matching reply. */
static gboolean
preview_query_winops (int tty_fd, const char *request, int code, int *px_w, int *px_h)
{
    char buf[256];
    size_t len = 0;
    int timeout_ms = 150;
    gboolean found = FALSE;

    if (write (tty_fd, request, strlen (request)) < 0)
        return FALSE;

    while (len < sizeof (buf) - 1 && timeout_ms > 0 && !found)
    {
        struct pollfd pfd;
        int pr;

        pfd.fd = tty_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        pr = poll (&pfd, 1, 50);
        if (pr < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr == 0)
        {
            timeout_ms -= 50;
            continue;
        }

        if ((pfd.revents & POLLIN) != 0)
        {
            ssize_t n = read (tty_fd, buf + len, sizeof (buf) - 1 - len);

            if (n > 0)
            {
                len += (size_t) n;
                buf[len] = '\0';
                found = preview_parse_winops_reply (buf, code, px_w, px_h);
            }
            else if (n == 0)
                break;
            else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                break;
        }
        else if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            break;

        timeout_ms -= 50;
    }

    return found;
}

/* Ask the terminal for its cell size in pixels. CSI 16t reports it directly;
 * CSI 14t reports the text area size and is used as a fallback. The result is
 * cached because it only depends on the font, not on the window size. */
void
panel_detect_cell_size (void)
{
    int tty_fd;

    if (terminal_cell_w > 0 && terminal_cell_h > 0)
        return;

    tty_fd = open ("/dev/tty", O_RDWR | O_NOCTTY);
    if (tty_fd < 0)
        return;

    {
        struct termios oldt;
        struct termios raw;
        gboolean have_tattr = (tcgetattr (tty_fd, &oldt) == 0);
        int px_w = 0;
        int px_h = 0;

        if (have_tattr)
        {
            raw = oldt;
            raw.c_lflag &= (tcflag_t) ~(ICANON | ECHO);
            raw.c_cc[VMIN] = 0;
            raw.c_cc[VTIME] = 0;
            (void) tcsetattr (tty_fd, TCSANOW, &raw);
        }

        if (preview_query_winops (tty_fd, "\033[16t", 6, &px_w, &px_h))
        {
            if (px_w >= 4 && px_w <= 64 && px_h >= 8 && px_h <= 64)
            {
                terminal_cell_w = px_w;
                terminal_cell_h = px_h;
            }
        }
        else if (preview_query_winops (tty_fd, "\033[14t", 4, &px_w, &px_h))
        {
            struct winsize ws;

            if (ioctl (tty_fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0)
            {
                int cw = px_w / ws.ws_col;
                int ch = px_h / ws.ws_row;

                if (cw >= 4 && cw <= 64 && ch >= 8 && ch <= 64)
                {
                    terminal_cell_w = cw;
                    terminal_cell_h = ch;
                }
            }
        }

        if (have_tattr)
            (void) tcsetattr (tty_fd, TCSANOW, &oldt);
    }

    close (tty_fd);
}

/* Pixel size of one terminal cell. Prefers the size reported by the terminal
 * over TIOCGWINSZ (which often reports zero or stale pixel dimensions), and
 * falls back to an 8x16 cell when nothing is known. */
static void
preview_cell_pixels (int *cell_w, int *cell_h)
{
    const char *override;
    int ow = 0;
    int oh = 0;

    /* Explicit override for terminals that report wrong dimensions. */
    override = getenv ("MSEE_CELL_SIZE");
    if (override != NULL && sscanf (override, "%d,%d", &ow, &oh) == 2 && ow > 0 && oh > 0)
    {
        *cell_w = ow;
        *cell_h = oh;
        return;
    }

    if (terminal_cell_w > 0 && terminal_cell_h > 0)
    {
        *cell_w = terminal_cell_w;
        *cell_h = terminal_cell_h;
        return;
    }

    *cell_w = 8;
    *cell_h = 16;

#ifdef TIOCGWINSZ
    {
        struct winsize ws;

        if (ioctl (STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0
            && ws.ws_xpixel > 0 && ws.ws_ypixel > 0)
        {
            int w = ws.ws_xpixel / ws.ws_col;
            int h = ws.ws_ypixel / ws.ws_row;

            if (w > 0 && h > 0)
            {
                *cell_w = w;
                *cell_h = h;
            }
        }
    }
#endif
}

static gboolean
preview_is_image (const char *path)
{
    const char *ext = strrchr (path, '.');
    if (ext == NULL)
        return FALSE;
    ext++;
    return (g_ascii_strcasecmp (ext, "png") == 0 || g_ascii_strcasecmp (ext, "jpg") == 0
            || g_ascii_strcasecmp (ext, "jpeg") == 0 || g_ascii_strcasecmp (ext, "gif") == 0
            || g_ascii_strcasecmp (ext, "bmp") == 0 || g_ascii_strcasecmp (ext, "webp") == 0
            || g_ascii_strcasecmp (ext, "tiff") == 0 || g_ascii_strcasecmp (ext, "tif") == 0
            || g_ascii_strcasecmp (ext, "xpm") == 0 || g_ascii_strcasecmp (ext, "ppm") == 0
            || g_ascii_strcasecmp (ext, "pgm") == 0 || g_ascii_strcasecmp (ext, "pbm") == 0
            || g_ascii_strcasecmp (ext, "heic") == 0 || g_ascii_strcasecmp (ext, "heif") == 0
            || g_ascii_strcasecmp (ext, "avif") == 0);
}

static gboolean
preview_is_audio (const char *path)
{
    const char *ext = strrchr (path, '.');
    if (ext == NULL)
        return FALSE;
    ext++;
    return (g_ascii_strcasecmp (ext, "mp3") == 0 || g_ascii_strcasecmp (ext, "m4a") == 0
            || g_ascii_strcasecmp (ext, "flac") == 0 || g_ascii_strcasecmp (ext, "ogg") == 0
            || g_ascii_strcasecmp (ext, "wav") == 0 || g_ascii_strcasecmp (ext, "aac") == 0);
}

static gboolean
preview_is_video (const char *path)
{
    const char *ext = strrchr (path, '.');
    if (ext == NULL)
        return FALSE;
    ext++;
    return (g_ascii_strcasecmp (ext, "mp4") == 0 || g_ascii_strcasecmp (ext, "mov") == 0
            || g_ascii_strcasecmp (ext, "mkv") == 0 || g_ascii_strcasecmp (ext, "avi") == 0
            || g_ascii_strcasecmp (ext, "webm") == 0 || g_ascii_strcasecmp (ext, "m4v") == 0);
}

static gboolean preview_is_document (const char *path);

static gboolean
preview_is_supported (const char *path)
{
    const char *ext = strrchr (path, '.');
    char extbuf[16];

    if (ext == NULL)
        return FALSE;
    ext++;
    g_strlcpy (extbuf, ext, sizeof (extbuf));

    if (preview_is_image (path))
        return TRUE;
    if (preview_is_video (path))
        return TRUE;
    if (preview_is_audio (path))
        return TRUE;
    if (g_ascii_strcasecmp (extbuf, "zip") == 0)
        return TRUE;
    if (g_ascii_strcasecmp (extbuf, "pdf") == 0)
        return TRUE;
    if (g_ascii_strcasecmp (extbuf, "html") == 0 || g_ascii_strcasecmp (extbuf, "htm") == 0)
        return TRUE;
    if (preview_is_document (path))
        return TRUE;
    return FALSE;
}

static gboolean
preview_is_document (const char *path)
{
    const char *ext = strrchr (path, '.');
    if (ext == NULL)
        return FALSE;
    ext++;
    return (g_ascii_strcasecmp (ext, "pdf") == 0 || g_ascii_strcasecmp (ext, "txt") == 0
            || g_ascii_strcasecmp (ext, "md") == 0 || g_ascii_strcasecmp (ext, "c") == 0
            || g_ascii_strcasecmp (ext, "h") == 0 || g_ascii_strcasecmp (ext, "cpp") == 0
            || g_ascii_strcasecmp (ext, "py") == 0 || g_ascii_strcasecmp (ext, "sh") == 0
            || g_ascii_strcasecmp (ext, "json") == 0 || g_ascii_strcasecmp (ext, "xml") == 0
            || g_ascii_strcasecmp (ext, "html") == 0 || g_ascii_strcasecmp (ext, "htm") == 0
            || g_ascii_strcasecmp (ext, "log") == 0);
}

static gboolean
preview_has (const char *name)
{
    gchar *path = g_find_program_in_path (name);
    if (path != NULL)
    {
        g_free (path);
        return TRUE;
    }
    return FALSE;
}

/* A helper killed while writing a sixel image leaves an unterminated DCS
 * sequence in the captured output. If that is sent to the terminal, the
 * terminal keeps waiting for the end of the graphic and appears to hang, so
 * always close the graphic before displaying the output. */
static void
preview_terminate_sixel (GString *out)
{
    const char *p;
    int opened = 0;
    int closed = 0;

    for (p = out->str; p != NULL && *p != '\0'; p++)
    {
        if (p[0] == '\033' && p[1] == 'P')
            opened++;
        else if (p[0] == '\033' && p[1] == '\\')
            closed++;
    }

    while (opened > closed)
    {
        g_string_append (out, "\033\\");
        closed++;
    }
}

/* Run a command and keep the raw output (it may be binary, e.g. RGB pixels). */
static GString *
preview_run_command_raw (const char *cmd)
{
    FILE *fp;
    GString *out;
    char buf[4096];
    size_t n;
    gchar *quoted_cmd;
    char *timed_cmd;

    quoted_cmd = g_shell_quote (cmd);
    timed_cmd = g_strdup_printf ("timeout -k 1 3 sh -c %s", quoted_cmd);
    g_free (quoted_cmd);

    fp = popen (timed_cmd, "r");
    g_free (timed_cmd);
    if (fp == NULL)
        return NULL;

    out = g_string_new ("");
    while ((n = fread (buf, 1, sizeof (buf), fp)) > 0)
        g_string_append_len (out, buf, n);
    pclose (fp);

    return out;
}

static char *
preview_run_command (const char *cmd)
{
    GString *out = preview_run_command_raw (cmd);

    if (out == NULL)
        return NULL;

    // strip leading/trailing newlines to avoid scrolling the terminal
    while (out->len > 0 && (out->str[0] == '\n' || out->str[0] == '\r'))
        g_string_erase (out, 0, 1);
    while (out->len > 0 && (out->str[out->len - 1] == '\n' || out->str[out->len - 1] == '\r'))
        g_string_truncate (out, out->len - 1);

    preview_terminate_sixel (out);
    return g_string_free (out, FALSE);
}

static char *
preview_run_argv (char **argv)
{
    GError *error = NULL;
    gchar *out = NULL;
    gint status = 0;
    GString *result;
    GPtrArray *targv;
    guint i;

    targv = g_ptr_array_new ();
    g_ptr_array_add (targv, (gpointer) "timeout");
    g_ptr_array_add (targv, (gpointer) "-k");
    g_ptr_array_add (targv, (gpointer) "1");
    g_ptr_array_add (targv, (gpointer) "3");
    for (i = 0; argv[i] != NULL; i++)
        g_ptr_array_add (targv, (gpointer) argv[i]);
    g_ptr_array_add (targv, NULL);

    if (!g_spawn_sync (NULL, (char **) targv->pdata, NULL,
                       G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL
                           | G_SPAWN_LEAVE_DESCRIPTORS_OPEN,
                       NULL, NULL, &out, NULL, &status, &error))
    {
        g_clear_error (&error);
        g_ptr_array_free (targv, TRUE);
        return NULL;
    }

    g_ptr_array_free (targv, TRUE);

    result = g_string_new (out != NULL ? out : "");
    g_free (out);
    preview_terminate_sixel (result);
    g_string_append (result, "\033[?25h");
    return g_string_free (result, FALSE);
}

/* Optional in-process sixel encoding through libsixel, loaded at runtime so
 * msee still works (via ImageMagick) when it is not installed. */
typedef int (*preview_sixel_write_fn) (const char *data, int size, void *priv);
typedef int (*preview_sixel_output_new_fn) (void **output, preview_sixel_write_fn write_fn,
                                           void *priv, void *allocator);
typedef void (*preview_sixel_output_unref_fn) (void *output);
typedef int (*preview_sixel_dither_new_fn) (void **dither, int ncolors, void *allocator);
typedef int (*preview_sixel_dither_initialize_fn) (void *dither, const unsigned char *pixels,
                                                   int width, int height, int pixelformat,
                                                   int method_for_large_palette,
                                                   int method_for_rep, int quality_mode);
typedef void (*preview_sixel_dither_set_diffusion_fn) (void *dither, int diffusion);
typedef void (*preview_sixel_dither_unref_fn) (void *dither);
typedef int (*preview_sixel_encode_fn) (const unsigned char *pixels, int width, int height,
                                       int depth, void *dither, void *output);

static struct
{
    gboolean tried;
    gboolean available;
    preview_sixel_output_new_fn output_new;
    preview_sixel_output_unref_fn output_unref;
    preview_sixel_dither_new_fn dither_new;
    preview_sixel_dither_initialize_fn dither_initialize;
    preview_sixel_dither_set_diffusion_fn dither_set_diffusion;
    preview_sixel_dither_unref_fn dither_unref;
    preview_sixel_encode_fn encode;
} preview_sixel_lib;

static gboolean
preview_sixel_lib_load (void)
{
    void *module;
    void *sym;

    if (preview_sixel_lib.tried)
        return preview_sixel_lib.available;
    preview_sixel_lib.tried = TRUE;

    module = dlopen ("libsixel.so.1", RTLD_LAZY);
    if (module == NULL)
        module = dlopen ("libsixel.so", RTLD_LAZY);
    if (module == NULL)
        return FALSE;

#define PREVIEW_LOAD_SIXEL(field, name, type)      \
    do                                            \
    {                                             \
        sym = dlsym (module, name);                \
        if (sym == NULL)                          \
            goto fail;                            \
        preview_sixel_lib.field = (type) sym;      \
    } while (0)

    PREVIEW_LOAD_SIXEL (output_new, "sixel_output_new", preview_sixel_output_new_fn);
    PREVIEW_LOAD_SIXEL (output_unref, "sixel_output_unref", preview_sixel_output_unref_fn);
    PREVIEW_LOAD_SIXEL (dither_new, "sixel_dither_new", preview_sixel_dither_new_fn);
    PREVIEW_LOAD_SIXEL (dither_initialize, "sixel_dither_initialize",
                        preview_sixel_dither_initialize_fn);
    PREVIEW_LOAD_SIXEL (dither_set_diffusion, "sixel_dither_set_diffusion_type",
                        preview_sixel_dither_set_diffusion_fn);
    PREVIEW_LOAD_SIXEL (dither_unref, "sixel_dither_unref", preview_sixel_dither_unref_fn);
    PREVIEW_LOAD_SIXEL (encode, "sixel_encode", preview_sixel_encode_fn);

#undef PREVIEW_LOAD_SIXEL

    preview_sixel_lib.available = TRUE;
    return TRUE;

  fail:
    dlclose (module);
    return FALSE;
}

static int
preview_sixel_write_cb (const char *data, int size, void *priv)
{
    GString *out = (GString *) priv;

    if (data != NULL && size > 0)
        g_string_append_len (out, data, size);
    return size;
}

/* Encode an RGB24 buffer as sixel with libsixel. Returns NULL when libsixel
 * is unavailable or the encoding fails (callers then fall back to convert). */
static char *
preview_sixel_encode_rgb (const guchar *pixels, int width, int height)
{
    GString *out;
    void *output = NULL;
    void *dither = NULL;
    gboolean ok = FALSE;

    if (pixels == NULL || width <= 0 || height <= 0 || !preview_sixel_lib_load ())
        return NULL;

    out = g_string_new ("");
    if (preview_sixel_lib.output_new (&output, preview_sixel_write_cb, out, NULL) != 0)
    {
        g_string_free (out, TRUE);
        return NULL;
    }

    if (preview_sixel_lib.dither_new (&dither, 256, NULL) != 0)
    {
        preview_sixel_lib.output_unref (output);
        g_string_free (out, TRUE);
        return NULL;
    }

    /* RGB888, automatic palette/rep/quality settings, no dithering for speed */
    if (preview_sixel_lib.dither_initialize (dither, pixels, width, height, 3, 0, 0, 0) == 0)
    {
        preview_sixel_lib.dither_set_diffusion (dither, 1);  // SIXEL_DIFFUSE_NONE
        ok = (preview_sixel_lib.encode (pixels, width, height, 3, dither, output) == 0
              && out->len > 0);
    }

    preview_sixel_lib.dither_unref (dither);
    preview_sixel_lib.output_unref (output);

    if (!ok)
    {
        g_string_free (out, TRUE);
        return NULL;
    }

    return g_string_free (out, FALSE);
}

static gboolean
preview_video_frame_write (const guchar *data, size_t len)
{
    size_t off = 0;

    if (preview_video_frame_fd < 0)
        return FALSE;

    while (off < len)
    {
        ssize_t n = pwrite (preview_video_frame_fd, data + off, len - off, (off_t) off);

        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            return FALSE;
        }
        if (n == 0)
            return FALSE;
        off += (size_t) n;
    }

    return ftruncate (preview_video_frame_fd, (off_t) len) == 0;
}

/* Read whatever is available on the stream without ever blocking the UI.
 * Returns TRUE when at least one byte was added to the frame buffer.
 * *stream_ended is set when the stream is closed or failed. */
static gboolean
preview_read_stream_step (int fd, guchar *buf, size_t len, size_t *fill, gboolean *stream_ended)
{
    gboolean got_data = FALSE;

    if (stream_ended != NULL)
        *stream_ended = FALSE;
    if (fd < 0 || buf == NULL || fill == NULL)
    {
        if (stream_ended != NULL)
            *stream_ended = TRUE;
        return FALSE;
    }

    while (*fill < len)
    {
        struct pollfd pfd;
        ssize_t n;
        int pr;

        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        pr = poll (&pfd, 1, 0);
        if (pr < 0)
        {
            if (errno == EINTR)
                continue;
            if (stream_ended != NULL)
                *stream_ended = TRUE;
            break;
        }
        if (pr == 0)
            break; /* no data right now: come back on the next idle pass */

        if ((pfd.revents & (POLLERR | POLLNVAL)) != 0)
        {
            if (stream_ended != NULL)
                *stream_ended = TRUE;
            break;
        }

        if ((pfd.revents & (POLLIN | POLLHUP)) == 0)
            break;

        n = read (fd, buf + *fill, len - *fill);
        if (n > 0)
        {
            *fill += (size_t) n;
            got_data = TRUE;
        }
        else if (n < 0)
        {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            if (stream_ended != NULL)
                *stream_ended = TRUE;
            break;
        }
        else
        {
            if (stream_ended != NULL)
                *stream_ended = TRUE;
            break;
        }
    }

    return got_data;
}

static void
preview_video_stream_stop (void)
{
    if (preview_video_stream != NULL)
    {
        /* Should not normally be used, but keep safe. */
        pclose (preview_video_stream);
        preview_video_stream = NULL;
    }

    if (preview_video_read_fd >= 0)
    {
        close (preview_video_read_fd);
        preview_video_read_fd = -1;
    }

    if (preview_video_pid > 0)
    {
        int status;

        kill (preview_video_pid, SIGTERM);
        /* reap without hanging; if still running, force kill */
        if (waitpid (preview_video_pid, &status, WNOHANG) == 0)
        {
            kill (preview_video_pid, SIGKILL);
            waitpid (preview_video_pid, &status, 0);
        }
        preview_video_pid = -1;
    }

    if (preview_video_frame_fd >= 0)
    {
        close (preview_video_frame_fd);
        preview_video_frame_fd = -1;
    }

    if (preview_video_frame_path != NULL)
    {
        g_unlink (preview_video_frame_path);
        g_free (preview_video_frame_path);
        preview_video_frame_path = NULL;
    }

    g_free (preview_video_frame_buf);
    preview_video_frame_buf = NULL;

    preview_video_frame_fill = 0;
    preview_video_last_data_time = 0;
    preview_video_stream_w = 0;
    preview_video_stream_h = 0;
    preview_video_stream_frame_bytes = 0;
}

static void
preview_video_stream_start (const char *path, int px_w, int px_h, double start_ts)
{
    char *quoted;
    char cmd[8192];
    char *tmpl;
    int fd;
    int pipefd[2];
    pid_t pid;

    preview_video_stream_stop ();
    if (px_w <= 0 || px_h <= 0)
        return;

    quoted = g_shell_quote (path);
    g_snprintf (cmd, sizeof (cmd),
                "ffmpeg -nostdin -loglevel error -ss %f -stream_loop -1 -threads 1 -i %s "
                "-an -sn -dn -sws_flags fast_bilinear "
                "-vf \"setpts=%f*PTS,fps=%f,scale=%d:%d:force_original_aspect_ratio=decrease:flags=fast_bilinear,"
                "pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=black\" "
                "-f rawvideo -pix_fmt rgb24 - 2>/dev/null",
                start_ts, quoted, 1.0 / preview_video_speed, preview_video_stream_fps, px_w, px_h, px_w, px_h);
    g_free (quoted);

    if (pipe (pipefd) != 0)
        return;

    pid = fork ();
    if (pid < 0)
    {
        close (pipefd[0]);
        close (pipefd[1]);
        return;
    }

    if (pid == 0)
    {
        close (pipefd[0]);
        if (pipefd[1] != STDOUT_FILENO)
        {
            dup2 (pipefd[1], STDOUT_FILENO);
            close (pipefd[1]);
        }
        /* keep stderr redirected by command; ensure stdin is /dev/null-ish via shell */
        execl ("/bin/sh", "sh", "-c", cmd, (char *) NULL);
        _exit (127);
    }

    close (pipefd[1]);
    preview_video_read_fd = pipefd[0];
    preview_video_pid = pid;

    preview_video_stream_w = px_w;
    preview_video_stream_h = px_h;
    preview_video_stream_frame_bytes = px_w * px_h * 3;
    preview_video_current_ts = start_ts;
    preview_video_frame_fill = 0;
    preview_video_last_data_time = g_get_monotonic_time ();

    preview_fps_frames = 0;
    preview_fps_window_start = 0;
    preview_fps_value = 0.0;

    if (g_file_test ("/dev/shm", G_FILE_TEST_IS_DIR) && access ("/dev/shm", W_OK) == 0)
        tmpl = g_strdup_printf ("/dev/shm/msee-frame-XXXXXX");
    else
        tmpl = g_strdup_printf ("%s/msee-frame-XXXXXX", mc_tmpdir ());

    fd = g_mkstemp (tmpl);
    if (fd >= 0)
    {
        int flags = fcntl (fd, F_GETFD);

        if (flags >= 0)
            fcntl (fd, F_SETFD, flags & ~FD_CLOEXEC);

        preview_video_frame_fd = fd;
        preview_video_frame_buf = g_malloc (preview_video_stream_frame_bytes);

        if (g_file_test ("/proc/self/fd", G_FILE_TEST_IS_DIR))
        {
            // anonymous shared-memory file: disappears when the fd is closed
            g_unlink (tmpl);
            g_free (tmpl);
            preview_video_frame_path = NULL;
        }
        else
            preview_video_frame_path = tmpl;
    }
    else
    {
        g_free (tmpl);
        preview_video_stream_stop ();
    }
}

static void
preview_generate (const char *path, int width, int height)
{
    char *quoted;
    char cmd[8192];
    int cell_w, cell_h;
    int px_w, px_h;

    MC_PTR_FREE (preview_cached_path);
    MC_PTR_FREE (preview_cached_data);
    preview_generation++;
    preview_cached_path = g_strdup (path);
    preview_cached_kind = 0;
    preview_cached_lines = 0;
    preview_cached_width = width;
    preview_cached_height = height;

    preview_cell_pixels (&cell_w, &cell_h);
    px_w = width * cell_w;
    px_h = height * cell_h;

    {
        const char *missing = NULL;

        if (preview_is_audio (path))
        {
            if (!preview_has ("ffprobe"))
                missing = "ffprobe";
        }
        else if (g_ascii_strcasecmp (strrchr (path, '.') ? strrchr (path, '.') + 1 : "", "zip") == 0)
        {
            if (!preview_has ("zipinfo"))
                missing = "zipinfo";
        }
        else if (g_ascii_strcasecmp (strrchr (path, '.') ? strrchr (path, '.') + 1 : "", "pdf") == 0)
        {
            if (!preview_has ("pdftotext"))
                missing = "pdftotext";
        }

        /* For image/video, missing tools are handled by a textual warning/description. */
        if (missing != NULL && !preview_is_image (path) && !preview_is_video (path))
        {
            char warn[256];
            g_snprintf (warn, sizeof (warn), "Missing helper app: %s", missing);
            preview_cached_data = g_strdup (warn);
            preview_cached_kind = 2;
            return;
        }
    }

    if (preview_is_image (path))
    {
        gboolean have_convert = preview_has ("convert");

        quoted = g_shell_quote (path);
        if (terminal_supports_sixel () && have_convert)
        {
            if (preview_sixel_lib_load ())
            {
                GString *rgb;

                /* ImageMagick only decodes/fits the image; libsixel encodes. */
                g_snprintf (cmd, sizeof (cmd),
                            "convert %s -filter Lanczos -resize %dx%d -background black -gravity center -extent %dx%d -depth 8 rgb:- 2>/dev/null",
                            quoted, px_w, px_h, px_w, px_h);
                rgb = preview_run_command_raw (cmd);
                if (rgb != NULL)
                {
                    if (rgb->len == (gsize) px_w * px_h * 3)
                        preview_cached_data = preview_sixel_encode_rgb ((const guchar *) rgb->str,
                                                                       px_w, px_h);
                    g_string_free (rgb, TRUE);
                }
            }

            if (preview_cached_data == NULL)
            {
                g_snprintf (cmd, sizeof (cmd),
                            "convert %s -filter Lanczos -resize %dx%d -background black -gravity center -extent %dx%d sixel:- 2>/dev/null; "
                            "printf '\\033[?25h'",
                            quoted, px_w, px_h, px_w, px_h);
                preview_cached_data = preview_run_command (cmd);
            }
            g_free (quoted);
            if (preview_cached_data != NULL)
                preview_cached_kind = 1;
        }
        else
        {
            /* No sixel renderer available: show description + install hint. */
            char *info = NULL;
            struct stat st;
            vfs_path_t *vstat;
            int st_ok;
            g_free (quoted);

            if (have_convert)
            {
                char *q = g_shell_quote (path);
                g_snprintf (cmd, sizeof (cmd),
                            "identify -format '%%w x %%h' %s 2>/dev/null | head -n 1",
                            q);
                g_free (q);
                info = preview_run_command (cmd);
            }
            vstat = vfs_path_from_str (path);
            st_ok = (mc_stat (vstat, &st) == 0);
            vfs_path_free (vstat, TRUE);
            {
                char *base = g_path_get_basename (path);
                char *size_str = st_ok ? g_format_size ((guint64) st.st_size) : g_strdup ("unknown");
                char desc[1024];
                const char *reason = terminal_supports_sixel ()
                    ? "Preview unavailable (missing ImageMagick)."
                    : "Preview unavailable (terminal does not support sixel graphics).";
                g_snprintf (desc, sizeof (desc),
                            "Image: %s\nResolution: %s\nSize: %s\n\n%s\nInstall ImageMagick and use a sixel-capable terminal for image preview.",
                            base,
                            (info != NULL && *info != '\0') ? info : "unknown",
                            size_str,
                            reason);
                g_free (base);
                g_free (size_str);
                preview_cached_data = g_strdup (desc);
            }
            g_free (info);
            preview_cached_kind = 2;
        }
    }
    else if (preview_is_video (path))
    {
        gboolean have_ffprobe = preview_has ("ffprobe");
        gboolean have_ffmpeg = preview_has ("ffmpeg");
        gboolean have_convert = preview_has ("convert");

        quoted = g_shell_quote (path);

        if (have_ffprobe && g_strcmp0 (preview_video_duration_path, path) != 0)
        {
            char *metadata;
            char **lines;
            int i;
            const char *section = NULL;
            char pending_codec[32] = "";

            g_snprintf (cmd, sizeof (cmd),
                        "ffprobe -v error -show_entries format=duration:stream=codec_type,codec_name,avg_frame_rate,bit_rate "
                        "-of default=noprint_wrappers=1 %s 2>/dev/null",
                        quoted);
            metadata = preview_run_command (cmd);

            preview_video_duration = 0.0;
            preview_video_frame_duration = 1.0 / PREVIEW_VIDEO_FPS;
            preview_video_bitrate = 0.0;
            preview_audio_bitrate = 0.0;
            preview_video_codec[0] = '\0';
            preview_audio_codec[0] = '\0';

            if (metadata != NULL)
            {
                lines = g_strsplit (metadata, "\n", -1);
                for (i = 0; lines[i] != NULL; i++)
                {
                    if (g_str_has_prefix (lines[i], "codec_name="))
                        g_strlcpy (pending_codec, lines[i] + strlen ("codec_name="),
                                   sizeof (pending_codec));
                    else if (g_str_has_prefix (lines[i], "codec_type="))
                    {
                        section = lines[i] + strlen ("codec_type=");
                        /* ffprobe prints codec_name before codec_type */
                        if (pending_codec[0] != '\0')
                        {
                            if (strcmp (section, "video") == 0)
                                g_strlcpy (preview_video_codec, pending_codec,
                                           sizeof (preview_video_codec));
                            else if (strcmp (section, "audio") == 0)
                                g_strlcpy (preview_audio_codec, pending_codec,
                                           sizeof (preview_audio_codec));
                            pending_codec[0] = '\0';
                        }
                    }
                    else if (g_str_has_prefix (lines[i], "duration="))
                        preview_video_duration =
                            g_ascii_strtod (lines[i] + strlen ("duration="), NULL);
                    else if (section != NULL && strcmp (section, "video") == 0
                             && g_str_has_prefix (lines[i], "avg_frame_rate="))
                    {
                        int num = 0;
                        int den = 0;

                        if (sscanf (lines[i] + strlen ("avg_frame_rate="), "%d/%d", &num, &den) == 2
                            && num > 0 && den > 0)
                            preview_video_frame_duration = (double) den / (double) num;
                    }
                    else if (section != NULL && g_str_has_prefix (lines[i], "bit_rate="))
                    {
                        double bps = g_ascii_strtod (lines[i] + strlen ("bit_rate="), NULL);

                        if (bps > 0.0)
                        {
                            if (strcmp (section, "video") == 0)
                                preview_video_bitrate = bps;
                            else if (strcmp (section, "audio") == 0)
                                preview_audio_bitrate = bps;
                        }
                    }
                }
                g_strfreev (lines);
                g_free (metadata);
            }

            g_free (preview_video_duration_path);
            preview_video_duration_path = g_strdup (path);
        }

        if (terminal_supports_sixel () && have_ffprobe && have_ffmpeg && have_convert)
        {
            if (preview_video_duration > 0.0)
            {
                // animation frames are produced from the persistent ffmpeg stream
                preview_cached_data = NULL;
                preview_cached_kind = 0;
            }
            else
            {
                // duration unavailable: show a single still frame
                g_snprintf (cmd, sizeof (cmd),
                            "ffmpeg -y -i %s -frames:v 1 -f image2pipe -vcodec png - 2>/dev/null | "
                            "convert - -filter Lanczos -resize %dx%d -background black -gravity center -extent %dx%d sixel:- 2>/dev/null; "
                            "printf '\\033[?25h'",
                            quoted, px_w, px_h, px_w, px_h);
                preview_cached_data = preview_run_command (cmd);
                if (preview_cached_data != NULL)
                    preview_cached_kind = 1;
            }
            g_free (quoted);
        }
        else
        {
            /* No sixel/renderer available: show description + install hint. */
            char *meta = NULL;
            struct stat st;
            if (have_ffprobe)
            {
                g_snprintf (cmd, sizeof (cmd),
                            "ffprobe -v error -show_entries format=duration,size:stream=width,height -of default=noprint_wrappers=1:nokey=0 %s 2>/dev/null | head -n 20",
                            quoted);
                meta = preview_run_command (cmd);
            }
            g_free (quoted);

            {
                char *base = g_path_get_basename (path);
                char *size_str = NULL;
                char desc[1024];
                const char *res = "unknown";
                char durbuf[64] = "unknown";
                char resbuf[64] = {0};
                vfs_path_t *vstat = vfs_path_from_str (path);

                if (mc_stat (vstat, &st) == 0)
                    size_str = g_format_size ((guint64) st.st_size);
                vfs_path_free (vstat, TRUE);
                if (preview_video_duration > 0.0)
                {
                    int total = (int) preview_video_duration;
                    g_snprintf (durbuf, sizeof (durbuf), "%02d:%02d:%02d", total / 3600, (total / 60) % 60, total % 60);
                }
                if (meta != NULL)
                {
                    /* try to extract width/height lines */
                    char *wline = strstr (meta, "width=");
                    char *hline = strstr (meta, "height=");
                    if (wline && hline)
                    {
                        int vw = atoi (wline + 6);
                        int vh = atoi (hline + 7);
                        if (vw > 0 && vh > 0)
                        {
                            g_snprintf (resbuf, sizeof (resbuf), "%dx%d", vw, vh);
                            res = resbuf;
                        }
                    }
                }

                {
                    const char *reason = terminal_supports_sixel ()
                        ? "Preview unavailable (missing ffmpeg/ImageMagick)."
                        : "Preview unavailable (terminal does not support sixel graphics).";
                    g_snprintf (desc, sizeof (desc),
                                "Video: %s\nResolution: %s\nSize: %s\nLength: %s\n\n%s\nInstall ffmpeg and ImageMagick, and use a sixel-capable terminal for video preview.",
                                base, res, size_str != NULL ? size_str : "unknown", durbuf, reason);
                }
                g_free (base);
                g_free (size_str);
                preview_cached_data = g_strdup (desc);
                preview_cached_kind = 2;
            }
            g_free (meta);
        }
    }
    else if (preview_is_audio (path))
    {
        quoted = g_shell_quote (path);
        g_snprintf (cmd, sizeof (cmd),
                    "ffprobe -v error -show_entries format=duration:format_tags=title,artist,album -of default=noprint_wrappers=1 %s 2>/dev/null",
                    quoted);
        g_free (quoted);
        preview_cached_data = preview_run_command (cmd);
        if (preview_cached_data != NULL)
            preview_cached_kind = 2;
    }
    else if (g_ascii_strcasecmp (strrchr (path, '.') ? strrchr (path, '.') + 1 : "", "zip") == 0)
    {
        quoted = g_shell_quote (path);
        g_snprintf (cmd, sizeof (cmd), "zipinfo -1 %s 2>/dev/null | head -n 10", quoted);
        g_free (quoted);
        preview_cached_data = preview_run_command (cmd);
        if (preview_cached_data != NULL)
            preview_cached_kind = 2;
    }
    else if (g_ascii_strcasecmp (strrchr (path, '.') ? strrchr (path, '.') + 1 : "", "html") == 0
             || g_ascii_strcasecmp (strrchr (path, '.') ? strrchr (path, '.') + 1 : "", "htm") == 0)
    {
        quoted = g_shell_quote (path);
        g_snprintf (cmd, sizeof (cmd), "sed -n '/<body/,/<\\/body>/p' %s 2>/dev/null | sed 's/<[^>]*>//g' | head -n %d", quoted, height);
        g_free (quoted);
        preview_cached_data = preview_run_command (cmd);
        if (preview_cached_data != NULL)
            preview_cached_kind = 2;
    }
    else
    {
        quoted = g_shell_quote (path);
        if (g_ascii_strcasecmp (strrchr (path, '.') ? strrchr (path, '.') + 1 : "", "pdf") == 0)
            g_snprintf (cmd, sizeof (cmd), "pdftotext -layout %s - 2>/dev/null | head -n %d", quoted, height);
        else
            g_snprintf (cmd, sizeof (cmd), "head -n %d %s 2>/dev/null", height, quoted);
        g_free (quoted);
        preview_cached_data = preview_run_command (cmd);
        if (preview_cached_data != NULL)
        {
            preview_cached_kind = 2;
            // count lines
            char *p = preview_cached_data;
            preview_cached_lines = 0;
            while (p != NULL && *p != '\0' && preview_cached_lines < height)
            {
                preview_cached_lines++;
                p = strchr (p, '\n');
                if (p != NULL)
                    p++;
            }
        }
    }
}

static void
preview_video_hook (void *data)
{
    WPanel *source_panel;
    const file_entry_t *fe;
    char *path;
    vfs_path_t *vpath;
    gint64 now;

    (void) data;

    if (!is_idle ())
    {
        if (!hook_present (idle_hook, preview_video_hook))
            add_hook (&idle_hook, preview_video_hook, NULL);
        return;
    }

    source_panel = (left_panel != NULL) ? left_panel : right_panel;
    if (source_panel == NULL || right_panel == NULL)
        return;

    fe = panel_current_entry (source_panel);
    if (fe == NULL || !preview_is_video (fe->fname->str) || preview_video_read_fd < 0)
    {
        delete_hook (&idle_hook, preview_video_hook);
        preview_video_stream_stop ();
        preview_animating = FALSE;
        return;
    }

    vpath = vfs_path_append_new (source_panel->cwd_vpath, fe->fname->str, (char *) NULL);
    path = vfs_path_to_str_flags (vpath, 0, VPF_NONE);

    if (preview_cached_path == NULL || strcmp (preview_cached_path, path) != 0)
    {
        // selection changed; reset handled in preview_render
        vfs_path_free (vpath, TRUE);
        g_free (path);
        return;
    }

    now = g_get_monotonic_time ();

    /* While paused the stream is left running (and blocked on a full pipe);
     * nothing is read or displayed unless a seek asked for one frame. */
    if (preview_video_paused && preview_video_step <= 0)
    {
        vfs_path_free (vpath, TRUE);
        g_free (path);
        return;
    }

    if (preview_video_stream_frame_bytes > 0 && preview_video_frame_buf != NULL
        && preview_video_frame_fd >= 0)
    {
        gboolean stream_ended = FALSE;
        gboolean got_data;

        /* Never wait for ffmpeg here: the idle hook runs in the UI thread and a
         * slow (or container-throttled) ffmpeg would otherwise freeze msee. */
        got_data = preview_read_stream_step (preview_video_read_fd, preview_video_frame_buf,
                                             (size_t) preview_video_stream_frame_bytes,
                                             &preview_video_frame_fill, &stream_ended);
        if (got_data)
            preview_video_last_data_time = now;

        /* Fullscreen: drop stale buffered frames so the newest one is shown.
         * Bounded so a frame is still displayed on every pass. */
        if (preview_fullscreen)
        {
            int dropped = 0;

            while (preview_video_frame_fill >= (size_t) preview_video_stream_frame_bytes
                   && dropped < 8)
            {
                struct pollfd pfd;

                pfd.fd = preview_video_read_fd;
                pfd.events = POLLIN;
                pfd.revents = 0;
                if (poll (&pfd, 1, 0) <= 0)
                    break;

                /* Discard the buffered frame and pull in the next one. */
                preview_video_frame_fill = 0;
                preview_video_current_ts +=
                    preview_video_speed / MAX (preview_video_stream_fps, 0.1);
                while (preview_video_duration > 0.0
                       && preview_video_current_ts >= preview_video_duration)
                    preview_video_current_ts -= preview_video_duration;
                dropped++;

                if (preview_read_stream_step (preview_video_read_fd, preview_video_frame_buf,
                                              (size_t) preview_video_stream_frame_bytes,
                                              &preview_video_frame_fill, &stream_ended))
                    preview_video_last_data_time = now;
                if (stream_ended)
                    break;
            }
        }

        if (preview_video_frame_fill >= (size_t) preview_video_stream_frame_bytes
            && !preview_fullscreen && preview_last_frame_time != 0
            && (now - preview_last_frame_time) < (gint64) (1000000.0 / PREVIEW_VIDEO_FPS))
        {
            /* A whole frame is buffered but it is too early to display it.
             * Keep it for the next idle pass. */
        }
        else if (preview_video_frame_fill >= (size_t) preview_video_stream_frame_bytes)
        {
            preview_video_frame_fill = 0;

            MC_PTR_FREE (preview_cached_data);

            /* Prefer libsixel (in-process); fall back to ImageMagick. */
            preview_cached_data = preview_sixel_encode_rgb (preview_video_frame_buf,
                                                           preview_video_stream_w,
                                                           preview_video_stream_h);
            if (preview_cached_data == NULL)
            {
                if (preview_video_frame_write (preview_video_frame_buf,
                                              preview_video_stream_frame_bytes))
                {
                    char size_arg[32];
                    char *file_arg;
                    char *argv[8];

                    g_snprintf (size_arg, sizeof (size_arg), "%dx%d",
                                preview_video_stream_w, preview_video_stream_h);
                    if (preview_video_frame_path != NULL)
                        file_arg = g_strdup_printf ("rgb:%s", preview_video_frame_path);
                    else
                        file_arg = g_strdup_printf ("rgb:/proc/self/fd/%d", preview_video_frame_fd);
                    argv[0] = "convert";
                    argv[1] = "-size";
                    argv[2] = size_arg;
                    argv[3] = "-depth";
                    argv[4] = "8";
                    argv[5] = file_arg;
                    argv[6] = "sixel:-";
                    argv[7] = NULL;

                    preview_cached_data = preview_run_argv (argv);
                    g_free (file_arg);
                }
                else
                    stream_ended = TRUE;
            }

            preview_cached_kind = 1;
            preview_generation++;
            preview_last_frame_time = now;
            mc_refresh ();

            /* advance the playback position by one preview frame */
            if (!preview_video_paused)
            {
                preview_video_current_ts +=
                    preview_video_speed / MAX (preview_video_stream_fps, 0.1);
                while (preview_video_duration > 0.0
                       && preview_video_current_ts >= preview_video_duration)
                    preview_video_current_ts -= preview_video_duration;
            }

            if (preview_video_paused && preview_video_step > 0)
                preview_video_step--;

            if (preview_hint_frames > 0)
                preview_hint_frames--;

            /* measure the rate of frames actually drawn */
            if (preview_fps_window_start == 0)
                preview_fps_window_start = now;
            else
            {
                preview_fps_frames++;
                if (now - preview_fps_window_start >= G_USEC_PER_SEC)
                {
                    preview_fps_value = (double) preview_fps_frames
                        * (double) G_USEC_PER_SEC / (double) (now - preview_fps_window_start);
                    preview_fps_frames = 0;
                    preview_fps_window_start = now;
                }
            }
        }

        if (stream_ended
            || (preview_video_last_data_time != 0
                && now - preview_video_last_data_time > PREVIEW_VIDEO_STALL_US))
        {
            // stream failed or stopped producing frames: stop the animation
            preview_video_stream_failed = TRUE;
            preview_video_stream_stop ();
            preview_animating = FALSE;
        }
    }
    else
    {
        preview_video_stream_failed = TRUE;
        preview_video_stream_stop ();
        preview_animating = FALSE;
    }

    vfs_path_free (vpath, TRUE);
    g_free (path);
}

gboolean
preview_is_animating (void)
{
    return preview_animating;
}

gboolean
preview_delay_pending (void)
{
    return preview_pending_path != NULL;
}

/* fd to watch for preview video data, or -1. Not exposed while a whole frame
 * is buffered: it is just waiting for its display slot and watching the pipe
 * would busy-loop the event loop. */
int
preview_video_input_fd (void)
{
    if (!preview_animating || preview_video_read_fd < 0)
        return -1;
    if (preview_video_paused && preview_video_step <= 0)
        return -1;
    if (preview_video_stream_frame_bytes > 0
        && preview_video_frame_fill >= (size_t) preview_video_stream_frame_bytes)
        return -1;
    return preview_video_read_fd;
}

/* How long the event loop may block before the preview needs attention, in
 * microseconds; 0 means no preview timeout is needed. While a whole frame is
 * buffered this is the time left until its display slot, so it is shown
 * exactly at the target frame rate instead of on the next coarse poll. */
gint64
preview_video_timeout_us (void)
{
    gint64 interval;
    gint64 now;

    if (!preview_animating)
        return 0;

    interval = (gint64) (1000000.0 / PREVIEW_VIDEO_FPS);

    /* No pacing cap in fullscreen: show a buffered frame immediately. */
    if (preview_fullscreen && preview_video_stream_frame_bytes > 0
        && preview_video_frame_fill >= (size_t) preview_video_stream_frame_bytes)
        return 1000;

    /* While paused nothing is displayed, so just keep a slow heartbeat. */
    if (preview_video_paused)
        return interval;

    if (preview_video_stream_frame_bytes <= 0 || preview_last_frame_time == 0
        || preview_video_frame_fill < (size_t) preview_video_stream_frame_bytes)
        return interval;  /* heartbeat: also drives the stall watchdog */

    now = g_get_monotonic_time ();
    if (now - preview_last_frame_time >= interval)
        return 1000;
    return interval - (now - preview_last_frame_time);
}

/* Restart the stream at ts, clamped to the clip. */
static void
preview_video_seek (double ts)
{
    int px_w = preview_video_stream_w;
    int px_h = preview_video_stream_h;
    char *path = g_strdup (preview_cached_path);

    if (preview_video_duration > 0.0)
    {
        if (ts < 0.0)
            ts = 0.0;
        if (ts >= preview_video_duration)
            ts = MAX (0.0, preview_video_duration - 0.05);
    }
    else if (ts < 0.0)
        ts = 0.0;

    preview_video_current_ts = ts;
    preview_last_frame_time = 0;
    preview_video_stream_failed = FALSE;

    /* Show the seek target even while paused. */
    if (preview_video_paused)
        preview_video_step = 1;

    if (path != NULL && px_w > 0 && px_h > 0)
        preview_video_stream_start (path, px_w, px_h, ts);
    g_free (path);

    mc_refresh ();
}

/* --------------------------------------------------------------------------------------------- */
/*** ffmpeg conversion of the previewed video ****************************************************/

static void preview_restore_panel (void);

#define PREVIEW_CONVERT_VIDEO_RATE "300k"
#define PREVIEW_CONVERT_AUDIO_RATE "50k"

typedef struct
{
    WDialog *dlg;
    WLabel *label;
    pid_t pid;
    int out_fd;
    int err_fd;
    GString *outbuf;
    GString *errbuf;
    gboolean out_eof;
    gboolean err_eof;
    gboolean finished;
    gboolean cancelled;
    int exit_status;
    char *out_path;
    char *in_name;
    char *video_rate;
    char *audio_rate;
    double duration;
    double out_time;
    double speed;
} preview_convert_t;

static void
preview_convert_read (preview_convert_t * cv, int fd, GString * buf, gboolean * eof)
{
    char tmp[4096];
    ssize_t n;

    if (fd < 0 || *eof)
        return;

    while ((n = read (fd, tmp, sizeof (tmp))) != 0)
    {
        if (n < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            if (errno == EINTR)
                continue;
            *eof = TRUE;
            break;
        }
        g_string_append_len (buf, tmp, n);
    }

    if (n == 0)
        *eof = TRUE;
}

/* Parse ffmpeg's -progress stream (key=value lines). */
static void
preview_convert_parse (preview_convert_t * cv)
{
    char *nl;

    while ((nl = strchr (cv->outbuf->str, '\n')) != NULL)
    {
        gsize line_len = (gsize) (nl - cv->outbuf->str);

        *nl = '\0';
        if (g_str_has_prefix (cv->outbuf->str, "out_time="))
        {
            int h = 0;
            int m = 0;
            double s = 0.0;

            if (sscanf (cv->outbuf->str + strlen ("out_time="), "%d:%d:%lf", &h, &m, &s) == 3)
                cv->out_time = h * 3600.0 + m * 60.0 + s;
        }
        else if (g_str_has_prefix (cv->outbuf->str, "speed="))
            cv->speed = g_strtod (cv->outbuf->str + strlen ("speed="), NULL);

        g_string_erase (cv->outbuf, 0, line_len + 1);
    }
}

static void
preview_convert_update (preview_convert_t * cv)
{
    char text[1024];
    char pctbuf[32] = "--";
    char etabuf[32] = "--:--";
    const char *out_name;

    if (cv->duration > 0.0)
    {
        double pct = cv->out_time / cv->duration * 100.0;

        if (pct > 99.9)
            pct = 99.9;
        g_snprintf (pctbuf, sizeof (pctbuf), "%.1f%%", pct);

        if (cv->speed > 0.01)
        {
            double eta = (cv->duration - cv->out_time) / cv->speed;

            if (eta < 0.0)
                eta = 0.0;
            g_snprintf (etabuf, sizeof (etabuf), "%02d:%02d", (int) (eta / 60), (int) eta % 60);
        }
    }

    out_name = strrchr (cv->out_path, PATH_SEP);
    out_name = (out_name != NULL) ? out_name + 1 : cv->out_path;

    g_snprintf (text, sizeof (text),
                _ ("Converting %s\n\n"
                   "ffmpeg -b:v %s -b:a %s\n-> %s\n\n"
                   "Progress: %s\n"
                   "ETA:      %s\n"
                   "Speed:    %.1fx"),
                cv->in_name, cv->video_rate, cv->audio_rate, out_name, pctbuf, etabuf,
                cv->speed);

    label_set_text (cv->label, text);
    widget_draw (WIDGET (cv->dlg));
    tty_refresh ();
}

static void
preview_convert_finish (preview_convert_t * cv)
{
    char text[1024];

    cv->finished = TRUE;

    if (cv->cancelled)
        g_snprintf (text, sizeof (text), _ ("Conversion cancelled."));
    else if (cv->exit_status == 0)
        g_snprintf (text, sizeof (text), _ ("Done: %s"), cv->out_path);
    else
        g_snprintf (text, sizeof (text), _ ("ffmpeg failed (status %d)\n%.400s"),
                    cv->exit_status, cv->errbuf->str);

    label_set_text (cv->label, text);
    widget_draw (WIDGET (cv->dlg));
    tty_refresh ();
}

static void
preview_convert_run (preview_convert_t * cv)
{
    dlg_init (cv->dlg);

    while (!cv->finished)
    {
        gboolean exited = FALSE;
        struct pollfd pfd;
        Gpm_Event event;
        int c;

        preview_convert_read (cv, cv->out_fd, cv->outbuf, &cv->out_eof);
        preview_convert_read (cv, cv->err_fd, cv->errbuf, &cv->err_eof);
        preview_convert_parse (cv);

        if (cv->pid > 0)
        {
            int status = 0;

            if (waitpid (cv->pid, &status, WNOHANG) == cv->pid)
            {
                cv->exit_status = WIFEXITED (status) ? WEXITSTATUS (status) : -1;
                cv->pid = -1;
            }
        }
        if (cv->pid <= 0)
            exited = TRUE;

        if (exited && cv->out_eof)
        {
            preview_convert_finish (cv);
            break;
        }

        preview_convert_update (cv);

        pfd.fd = cv->out_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        (void) poll (&pfd, 1, 100);

        event.x = -1;
        c = tty_get_event (&event, FALSE, FALSE);
        if (c != EV_NONE)
        {
            cv->dlg->ret_value = 0;
            dlg_process_event (cv->dlg, c, &event);
            if (cv->dlg->ret_value == B_CANCEL || widget_get_state (WIDGET (cv->dlg), WST_CLOSED))
                cv->cancelled = TRUE;

            if (cv->cancelled)
            {
                if (cv->pid > 0)
                {
                    kill (cv->pid, SIGTERM);
                    waitpid (cv->pid, NULL, 0);
                    cv->pid = -1;
                }
                preview_convert_finish (cv);
            }
        }
    }

    dlg_run_done (cv->dlg);
    widget_destroy (WIDGET (cv->dlg));
}

static void preview_convert_run_ffmpeg (const char *out_path, const char *video_rate,
                                        const char *audio_rate);

typedef struct
{
    unsigned long name_id;
    unsigned long video_id;
    unsigned long audio_id;
    unsigned long custom_video_id;
    unsigned long custom_audio_id;
    const char *const *video_presets;
    const char *const *audio_presets;
    const char *base;
    char *last_suggestion;
} preview_convert_options_t;

static preview_convert_options_t preview_convert_options;

/* Keep the suggested output name in sync with the selected bitrates, unless
 * the user has edited it. */
static cb_ret_t
preview_convert_options_cb (Widget *w, Widget *sender, widget_msg_t msg, int parm, void *data)
{
    preview_convert_options_t *st = &preview_convert_options;

    if (msg == MSG_NOTIFY && sender != NULL
        && (sender->id == st->video_id || sender->id == st->audio_id))
    {
        WRadio *vr = RADIO (widget_find_by_id (w, st->video_id));
        WRadio *ar = RADIO (widget_find_by_id (w, st->audio_id));
        WInput *name = INPUT (widget_find_by_id (w, st->name_id));
        WInput *cv = INPUT (widget_find_by_id (w, st->custom_video_id));
        WInput *ca = INPUT (widget_find_by_id (w, st->custom_audio_id));

        if (vr != NULL && ar != NULL && name != NULL)
        {
            const char *v = (vr->sel == 3 && cv != NULL && *input_get_ctext (cv) != '\0')
                ? input_get_ctext (cv) : st->video_presets[MIN (vr->sel, 2)];
            const char *a = (ar->sel == 3 && ca != NULL && *input_get_ctext (ca) != '\0')
                ? input_get_ctext (ca) : st->audio_presets[MIN (ar->sel, 2)];

            if (g_strcmp0 (input_get_ctext (name), st->last_suggestion) == 0)
            {
                char *suggestion = g_strdup_printf ("%s.v%sa%s.mp4", st->base, v, a);

                input_assign_text (name, suggestion);
                g_free (st->last_suggestion);
                st->last_suggestion = suggestion;
            }
        }
        return MSG_HANDLED;
    }

    return dlg_default_callback (w, sender, msg, parm, data);
}

/* Ask for the bitrates and output name, then convert the previewed video. */
static void
preview_convert_video (void)
{
    WPanel *panel = (left_panel != NULL) ? left_panel : right_panel;
    const file_entry_t *fe = panel_current_entry (panel);
    const char *video_presets[] = { "300k", "500k", "1000k", _ ("custom") };
    const char *audio_presets[] = { "50k", "64k", "128k", _ ("custom") };
    preview_convert_options_t *st = &preview_convert_options;
    char *path;
    char *dir;
    char *base;
    char *dot;
    char *out_name = NULL;
    char *custom_video = NULL;
    char *custom_audio = NULL;
    int video_sel = 0;
    int audio_sel = 0;
    int val;

    if (fe == NULL || preview_cached_path == NULL || preview_video_duration <= 0.0)
        return;

    path = g_strdup (preview_cached_path);
    dir = g_path_get_dirname (path);
    base = g_path_get_basename (path);
    dot = strrchr (base, '.');
    if (dot != NULL && dot != base)
        *dot = '\0';

    memset (st, 0, sizeof (*st));
    st->video_presets = video_presets;
    st->audio_presets = audio_presets;
    st->base = base;
    st->last_suggestion = g_strdup_printf ("%s.v%sa%s.mp4", base, PREVIEW_CONVERT_VIDEO_RATE,
                                          PREVIEW_CONVERT_AUDIO_RATE);

    {
        quick_widget_t quick_widgets[] = {
            // clang-format off
            QUICK_LABELED_INPUT (_ ("Output file:"), input_label_above, st->last_suggestion,
                                 "convert-out", &out_name, &st->name_id, FALSE, FALSE,
                                 INPUT_COMPLETE_FILENAMES),
            QUICK_SEPARATOR (FALSE),
            QUICK_START_COLUMNS,
                QUICK_RADIO (4, video_presets, &video_sel, &st->video_id),
            QUICK_NEXT_COLUMN,
                QUICK_RADIO (4, audio_presets, &audio_sel, &st->audio_id),
            QUICK_STOP_COLUMNS,
            QUICK_START_COLUMNS,
                QUICK_LABELED_INPUT (_ ("Custom video:"), input_label_above,
                                     PREVIEW_CONVERT_VIDEO_RATE, "convert-vrate", &custom_video,
                                     &st->custom_video_id, FALSE, FALSE, INPUT_COMPLETE_NONE),
            QUICK_NEXT_COLUMN,
                QUICK_LABELED_INPUT (_ ("Custom audio:"), input_label_above,
                                     PREVIEW_CONVERT_AUDIO_RATE, "convert-arate", &custom_audio,
                                     &st->custom_audio_id, FALSE, FALSE, INPUT_COMPLETE_NONE),
            QUICK_STOP_COLUMNS,
            QUICK_BUTTONS_OK_CANCEL,
            // clang-format on
        };
        quick_dialog_t qdlg = {
            .rect = { -1, -1, 0, 76 },
            .title = _ ("Convert video"),
            .help = "[Convert]",
            .widgets = quick_widgets,
            .callback = preview_convert_options_cb,
            .mouse_callback = NULL,
        };

        /* Hide the preview pane while the conversion dialogs are up. */
        preview_hidden = TRUE;
        preview_video_paused = TRUE;
        val = quick_dialog (&qdlg);
    }

    if (val == B_ENTER)
    {
        const char *video_rate = (video_sel == 3 && custom_video != NULL && *custom_video != '\0')
            ? custom_video : video_presets[MIN (video_sel, 2)];
        const char *audio_rate = (audio_sel == 3 && custom_audio != NULL && *custom_audio != '\0')
            ? custom_audio : audio_presets[MIN (audio_sel, 2)];
        char *out_path;

        /* Final sync in case a rate changed without a notify. */
        if (g_strcmp0 (out_name, st->last_suggestion) == 0)
        {
            g_free (out_name);
            out_name = g_strdup_printf ("%s.v%sa%s.mp4", base, video_rate, audio_rate);
        }

        out_path = g_path_is_absolute (out_name) ? g_strdup (out_name)
                                                : g_build_filename (dir, out_name, NULL);
        preview_convert_run_ffmpeg (out_path, video_rate, audio_rate);
        g_free (out_path);
    }

    preview_video_paused = FALSE;
    preview_hidden = FALSE;
    mc_refresh ();

    g_free (path);
    g_free (dir);
    g_free (base);
    g_free (st->last_suggestion);
    g_free (out_name);
    g_free (custom_video);
    g_free (custom_audio);
}

/* Run ffmpeg on the previewed video, showing progress and ETA. */
static void
preview_convert_run_ffmpeg (const char *out_path, const char *video_rate,
                            const char *audio_rate)
{
    WPanel *panel = (left_panel != NULL) ? left_panel : right_panel;
    const file_entry_t *fe;
    char *path;
    char *quoted_in;
    char *quoted_out;
    char *cmd = NULL;
    int outpipe[2] = { -1, -1 };
    int errpipe[2] = { -1, -1 };
    pid_t pid;
    preview_convert_t *cv;

    fe = panel_current_entry (panel);
    if (fe == NULL || preview_cached_path == NULL || preview_video_duration <= 0.0)
        return;

    path = g_strdup (preview_cached_path);

    quoted_in = g_shell_quote (path);
    quoted_out = g_shell_quote (out_path);
    cmd = g_strdup_printf ("ffmpeg -y -nostdin -loglevel error -i %s -b:v %s -b:a %s"
                           " -progress pipe:1 -nostats %s",
                           quoted_in, video_rate, audio_rate, quoted_out);
    g_free (quoted_in);
    g_free (quoted_out);

    if (pipe (outpipe) != 0)
        goto cleanup;
    if (pipe (errpipe) != 0)
        goto cleanup;

    pid = fork ();
    if (pid < 0)
        goto cleanup;

    if (pid == 0)
    {
        close (outpipe[0]);
        close (errpipe[0]);
        dup2 (outpipe[1], STDOUT_FILENO);
        dup2 (errpipe[1], STDERR_FILENO);
        if (outpipe[1] != STDOUT_FILENO)
            close (outpipe[1]);
        if (errpipe[1] != STDERR_FILENO)
            close (errpipe[1]);
        execl ("/bin/sh", "sh", "-c", cmd, (char *) NULL);
        _exit (127);
    }

    close (outpipe[1]);
    outpipe[1] = -1;
    close (errpipe[1]);
    errpipe[1] = -1;
    fcntl (outpipe[0], F_SETFL, fcntl (outpipe[0], F_GETFL) | O_NONBLOCK);
    fcntl (errpipe[0], F_SETFL, fcntl (errpipe[0], F_GETFL) | O_NONBLOCK);

    cv = g_new0 (preview_convert_t, 1);
    cv->pid = pid;
    cv->out_fd = outpipe[0];
    cv->err_fd = errpipe[0];
    outpipe[0] = -1;
    errpipe[0] = -1;
    cv->outbuf = g_string_new ("");
    cv->errbuf = g_string_new ("");
    cv->out_path = g_strdup (out_path);
    cv->in_name = g_strdup (fe->fname->str);
    cv->video_rate = g_strdup (video_rate);
    cv->audio_rate = g_strdup (audio_rate);
    cv->duration = preview_video_duration;

    cv->dlg = dlg_create (TRUE, 0, 0, 13, MIN (COLS - 2, 76), WPOS_CENTER | WPOS_TRYUP, FALSE,
                         dialog_colors, NULL, NULL, "[Convert]", _ ("Converting video"));
    cv->label = label_new (2, 3, "");
    group_add_widget (GROUP (cv->dlg), cv->label);
    group_add_widget (GROUP (cv->dlg),
                      button_new (10, (WIDGET (cv->dlg)->rect.cols - 10) / 2, B_CANCEL,
                                  NORMAL_BUTTON, _ ("&Cancel"), NULL));

    preview_video_paused = TRUE;
    preview_convert_run (cv);
    preview_video_paused = FALSE;

    if (cv->cancelled)
        g_unlink (out_path);
    else if (cv->exit_status == 0)
        update_panels (UP_RELOAD, UP_KEEPSEL);

    g_string_free (cv->outbuf, TRUE);
    g_string_free (cv->errbuf, TRUE);
    g_free (cv->out_path);
    g_free (cv->in_name);
    g_free (cv->video_rate);
    g_free (cv->audio_rate);
    g_free (cv);

  cleanup:
    if (outpipe[0] >= 0)
        close (outpipe[0]);
    if (outpipe[1] >= 0)
        close (outpipe[1]);
    if (errpipe[0] >= 0)
        close (errpipe[0]);
    if (errpipe[1] >= 0)
        close (errpipe[1]);
    g_free (path);
    g_free (cmd);
}

static void
preview_video_save_frame (void)
{
    char *dir;
    const char *base;
    char *name;
    char *dot;
    char out_name[1024];
    char *out_path;
    char *quoted_in;
    char *quoted_out;
    char size_arg[32];
    char cmd[8192];
    char *r;
    int frame_no;
    struct stat st;
    gboolean saved = FALSE;
    gboolean was_paused;
    gboolean was_hidden;

    if (preview_cached_path == NULL || preview_video_frame_buf == NULL
        || preview_video_stream_w <= 0 || preview_video_stream_h <= 0)
        return;

    frame_no = (preview_video_frame_duration > 0.0)
                   ? (int) (preview_video_current_ts / preview_video_frame_duration + 0.5)
                   : 0;

    dir = g_path_get_dirname (preview_cached_path);
    base = x_basename (preview_cached_path);
    name = g_strdup (base);
    dot = strrchr (name, '.');
    if (dot != NULL && dot != name)
        *dot = '\0';

    g_snprintf (out_name, sizeof (out_name), "%s-%06d.jpg", name, frame_no);
    out_path = g_build_filename (dir, out_name, (char *) NULL);

    /* preview_run_command() discards ffmpeg's exit status, so first remove
     * any earlier save of this frame: a non-empty output file afterwards
     * means that this run succeeded. */
    g_unlink (out_path);

    if (preview_video_frame_write (preview_video_frame_buf,
                                   (size_t) preview_video_stream_frame_bytes))
    {
        if (preview_video_frame_path != NULL)
        {
            quoted_in = g_shell_quote (preview_video_frame_path);
        }
        else
        {
            char fd_path[64];

            g_snprintf (fd_path, sizeof (fd_path), "/proc/self/fd/%d", preview_video_frame_fd);
            quoted_in = g_shell_quote (fd_path);
        }

        quoted_out = g_shell_quote (out_path);
        g_snprintf (size_arg, sizeof (size_arg), "%dx%d", preview_video_stream_w,
                    preview_video_stream_h);
        g_snprintf (cmd, sizeof (cmd),
                    "ffmpeg -y -nostdin -loglevel error -f rawvideo -pix_fmt rgb24 -s %s -i %s "
                    "-frames:v 1 -q:v 2 %s 2>/dev/null",
                    size_arg, quoted_in, quoted_out);
        g_free (quoted_in);
        g_free (quoted_out);
        r = preview_run_command (cmd);
        g_free (r);

        saved = (stat (out_path, &st) == 0 && st.st_size > 0);
    }

    /* Acknowledge the result in a modal dialog. Pause the video and hide
     * the preview pane while it is up so that the idle hook, which dialogs
     * run, does not feed or draw frames over it (as for the rename hotkey). */
    was_paused = preview_video_paused;
    was_hidden = preview_hidden;
    preview_set_hidden (TRUE);
    preview_video_paused = TRUE;
    if (saved)
        message (D_NORMAL, _("Save frame"), _("Frame saved to %s"), out_path);
    else
        message (D_ERROR, MSG_ERROR, _("Cannot save frame to %s"), out_path);
    preview_video_paused = was_paused;

    if (saved)
    {
        /* Reload the panels, keeping the current selection, so that the
         * saved frame appears in the left pane right away. */
        update_panels (UP_RELOAD, UP_KEEPSEL);
    }

    /* Unhiding forces the preview to be redrawn over the dialog; this also
     * covers the case where the video was paused and would not redraw. */
    preview_set_hidden (was_hidden);
    if (!was_hidden)
        mc_refresh ();

    g_free (out_path);
    g_free (name);
    g_free (dir);
}

/* Handle playback hotkeys while a video preview is active. Returns TRUE when
 * the key was consumed. */
static void preview_fullscreen_enter (void);

gboolean
preview_video_key (int key)
{
    if (!preview_animating)
        return FALSE;

    switch (key)
    {
    case ' ':
        preview_video_paused = !preview_video_paused;
        if (!preview_video_paused)
            preview_video_step = 0;
        mc_refresh ();
        return TRUE;

    case '[':
        preview_video_seek (preview_video_current_ts - preview_video_duration * 0.05);
        return TRUE;

    case ']':
        preview_video_seek (preview_video_current_ts + preview_video_duration * 0.05);
        return TRUE;

    case KEY_LEFT:
    case KEY_RIGHT:
        /* Stepping frames only makes sense while paused. */
        preview_video_paused = TRUE;
        preview_video_seek (preview_video_current_ts + (key == KEY_RIGHT
                                                       ? preview_video_frame_duration
                                                       : -preview_video_frame_duration));
        return TRUE;

    case '+':
        preview_video_speed += PREVIEW_VIDEO_SPEED_STEP;
        preview_video_seek (preview_video_current_ts);
        return TRUE;

    case '-':
        if (preview_video_speed > PREVIEW_VIDEO_SPEED_MIN)
        {
            preview_video_speed -= PREVIEW_VIDEO_SPEED_STEP;
            preview_video_seek (preview_video_current_ts);
        }
        return TRUE;

    case KEY_HOME:
        preview_video_seek (0.0);
        return TRUE;

    case 'r':
    {
        WPanel *panel;

        if (preview_fullscreen)
            return FALSE;

        panel = (left_panel != NULL) ? left_panel : right_panel;
        if (panel != NULL)
        {
            gboolean was_paused = preview_video_paused;

            /* Stop feeding frames while the modal rename dialog is up. */
            preview_video_paused = TRUE;
            rename_cmd_local (panel);
            preview_video_paused = was_paused;
        }
        return TRUE;
    }

    case 'c':
        if (preview_fullscreen)
            return FALSE;
        preview_convert_video ();
        return TRUE;

    case 's':
        preview_video_save_frame ();
        return TRUE;

    case 'f':
        if (!preview_fullscreen)
        {
            WPanel *panel = (left_panel != NULL) ? left_panel : right_panel;

            if (panel != NULL)
                view_cmd (panel);
        }
        return TRUE;

    case KEY_END:
    {
        /* 95% of the clip, or the last 30 seconds, whichever is longer */
        double target = preview_video_duration * 0.95;

        if (preview_video_duration - 30.0 > target)
            target = preview_video_duration - 30.0;
        preview_video_seek (target);
        return TRUE;
    }

    default:
        return FALSE;
    }
}

/* --------------------------------------------------------------------------------------------- */
/*** full screen preview ***********************************************************************/

static void preview_video_caption (const char *fname, int width, double duration, double ts,
                                   char *caption, size_t caption_size, int *bar_offset,
                                   int *bar_width);

static void
preview_fullscreen_help (void)
{
    if (preview_animating)
        message (D_NORMAL, _ ("Fullscreen preview"),
                 _ ("Space: play/pause\n"
                    "[ ]: seek 5%\n"
                    "Left/Right: step one frame\n"
                    "+/-: change speed\n"
                    "Home/End: start/end\n"
                    "s: save frame\n"
                    "f/F10/Esc: exit"));
    else
        message (D_NORMAL, _ ("Fullscreen preview"), _ ("f/F10/Esc: exit"));
}

static void
preview_fullscreen_loop (void)
{
    WPanel *panel = (left_panel != NULL) ? left_panel : right_panel;
    Gpm_Event event;

    while (TRUE)
    {
        int c;

        if (tty_got_winch ())
            dialog_change_screen_size ();

        if (is_idle ())
            execute_hooks (idle_hook);

        event.x = -1;
        c = tty_get_event (&event, FALSE, TRUE);

        if (c == EV_MOUSE)
        {
            if ((event.type & GPM_DOWN) != 0 && event.y == LINES - 2 && event.x >= 1
                && preview_video_duration > 0.0)
            {
                /* progress bar row: seek to the clicked position */
                const file_entry_t *fe = (panel != NULL) ? panel_current_entry (panel) : NULL;

                if (fe != NULL)
                {
                    char caption[512];
                    int bar_offset = 0;
                    int bar_width = 0;

                    preview_video_caption (fe->fname->str, COLS, preview_video_duration,
                                           preview_video_current_ts, caption, sizeof (caption),
                                           &bar_offset, &bar_width);
                    if (bar_width > 1 && event.x - 1 >= bar_offset
                        && event.x - 1 < bar_offset + bar_width)
                    {
                        int rel = (event.x - 1) - bar_offset;
                        int pct = rel * 100 / (bar_width - 1);

                        preview_video_seek (preview_video_duration * pct / 100.0);
                    }
                }
            }
            else if ((event.type & GPM_DOWN) != 0 && event.y == LINES && event.x >= 1)
            {
                WButtonBar *bb = preview_fs_bar;
                int button = -1;
                int i;

                if (bb != NULL)
                    for (i = 0; i < BUTTONBAR_LABELS_NUM; i++)
                        if (bb->labels[i].end_coord > event.x - 1)
                        {
                            button = i;
                            break;
                        }

                if (button == 0)
                    preview_fullscreen_help ();
                else if (button == 2 || button == 9)
                    break;
            }
            continue;
        }
        if (c == EV_NONE)
            continue;
        if (c == 'f' || is_abort_char (c))
            break;
        if (c == KEY_F (1))
        {
            preview_fullscreen_help ();
            continue;
        }
        preview_video_key (c);
    }
}

static void
preview_fullscreen_enter (void)
{
    preview_fullscreen = TRUE;
    preview_hint_frames = 0;
    preview_video_paused = FALSE;
    preview_video_step = 0;

    /* No artificial frame cap in fullscreen: ask for the source rate (capped)
     * and let the pipeline run as fast as it can. */
    if (preview_video_frame_duration > 0.0)
        preview_video_stream_fps = MIN (1.0 / preview_video_frame_duration, 30.0);
    if (preview_video_stream_fps < PREVIEW_VIDEO_FPS)
        preview_video_stream_fps = PREVIEW_VIDEO_FPS;

    preview_render ();

    preview_fullscreen_loop ();

    preview_fullscreen = FALSE;
    preview_video_stream_fps = PREVIEW_VIDEO_FPS;
    if (preview_fs_bar != NULL)
    {
        widget_destroy (WIDGET (preview_fs_bar));
        preview_fs_bar = NULL;
    }
    /* The fullscreen image was written outside S-Lang's screen buffer, so its
     * cached content still looks valid; force every line to be redrawn. */
    SLsmg_touch_lines (0, (unsigned int) LINES);
    repaint_screen ();
}

/* Key handling for the preview pane: f enters fullscreen for the previewed
 * image/video, video playback keys are handled while a video is active. */
gboolean
preview_key (int key)
{
    if (key == 'f' && !preview_fullscreen && preview_cached_kind == 1
        && preview_cached_data != NULL)
    {
        WPanel *panel = (left_panel != NULL) ? left_panel : right_panel;

        if (panel != NULL)
        {
            view_cmd (panel);
            return TRUE;
        }
    }

    return preview_video_key (key);
}

/* Used by the view command: show the fullscreen preview instead of the text
 * viewer when the file being viewed is the previewed image or video. */
gboolean
preview_fullscreen_view (WPanel *panel)
{
    const file_entry_t *fe;
    vfs_path_t *vpath;
    char *path_str;
    gboolean match;

    if (panel == NULL || !preview_enabled || !terminal_supports_sixel ())
        return FALSE;

    fe = panel_current_entry (panel);
    if (fe == NULL
        || !(preview_is_video (fe->fname->str) || preview_is_image (fe->fname->str)))
        return FALSE;

    vpath = vfs_path_append_new (panel->cwd_vpath, fe->fname->str, (char *) NULL);
    path_str = vfs_path_to_str_flags (vpath, 0, VPF_NONE);
    vfs_path_free (vpath, TRUE);

    match = (preview_cached_path != NULL && strcmp (preview_cached_path, path_str) == 0);
    g_free (path_str);

    if (!match)
        return FALSE;

    preview_fullscreen_enter ();
    return TRUE;
}

/* Viewer-style menu bar shown at the bottom in fullscreen mode. */
static WButtonBar *
preview_fullscreen_bar (void)
{
    if (preview_fs_bar == NULL)
    {
        preview_fs_bar = buttonbar_new ();
        buttonbar_set_label (preview_fs_bar, 1, Q_ ("ButtonBar|Help"), NULL, NULL);
        buttonbar_set_label (preview_fs_bar, 2, Q_ ("ButtonBar|Wrap"), NULL, NULL);
        buttonbar_set_label (preview_fs_bar, 3, Q_ ("ButtonBar|Quit"), NULL, NULL);
        buttonbar_set_label (preview_fs_bar, 4, Q_ ("ButtonBar|Hex"), NULL, NULL);
        buttonbar_set_label (preview_fs_bar, 5, Q_ ("ButtonBar|Goto"), NULL, NULL);
        buttonbar_set_label (preview_fs_bar, 7, Q_ ("ButtonBar|Search"), NULL, NULL);
        buttonbar_set_label (preview_fs_bar, 8, Q_ ("ButtonBar|Parse"), NULL, NULL);
        buttonbar_set_label (preview_fs_bar, 9, Q_ ("ButtonBar|Format"), NULL, NULL);
        buttonbar_set_label (preview_fs_bar, 10, Q_ ("ButtonBar|Quit"), NULL, NULL);
    }

    return preview_fs_bar;
}

/* Temporarily suppress drawing the preview pane (e.g. while the text viewer
 * is open on top of the panels). */
void
preview_set_hidden (gboolean hidden)
{
    if (preview_hidden && !hidden)
    {
        /* The screen was overwritten while the preview was hidden (e.g. by
         * the internal viewer), so force the next render to redraw it. */
        preview_drawn_generation = (guint) -1;
        preview_overlay_active = FALSE;
        /* The viewer left the terminal out of sync with S-Lang's virtual
         * screen; force every line to be re-emitted. */
        SLsmg_touch_lines (0, (unsigned int) LINES);
    }
    preview_hidden = hidden;
}

void
preview_toggle (void)
{
    preview_enabled = !preview_enabled;

    if (!preview_enabled)
    {
        preview_video_stream_stop ();
        preview_animating = FALSE;
    }
    else
        preview_video_stream_failed = FALSE;

    mc_refresh ();
}

static void
preview_restore_panel (void)
{
    Widget *w;

    if (!preview_overlay_active || right_panel == NULL)
        return;

    w = WIDGET (right_panel);
    preview_overlay_active = FALSE;

    if (widget_get_state (w, WST_VISIBLE))
    {
        int preview_h = w->rect.lines / 2;
        int preview_y = w->rect.y + w->rect.lines - preview_h;

        // bypass widget_draw(): the panel's owner group may not be active
        w->callback (w, NULL, MSG_DRAW, 0, NULL);

        // the preview was drawn directly, outside S-Lang's virtual screen;
        // force the restored cells to be emitted on the next refresh
        if (preview_h > 0)
            SLsmg_touch_lines (preview_y, (unsigned int) preview_h);
        tty_refresh ();
    }
}

/* Compact bitrate string, e.g. 1.5Mb/s or 256kb/s. */
static void
preview_format_bitrate (double bps, char *buf, size_t size)
{
    if (bps >= 1000000.0)
        g_snprintf (buf, size, "%.1fMb/s", bps / 1000000.0);
    else if (bps >= 1000.0)
        g_snprintf (buf, size, "%.0fkb/s", bps / 1000.0);
    else
        g_snprintf (buf, size, "%.0fb/s", bps);
}

/* Append " field" to a left-aligned line if it still fits in width cells. */
static void
preview_append_field (char *info, size_t info_size, int width, int *len, const char *field)
{
    int field_len = (int) strlen (field);

    if (*len + 1 + field_len > width)
        return;
    g_strlcat (info, " ", info_size);
    g_strlcat (info, field, info_size);
    *len += 1 + field_len;
}

/* Build the info line shown above the progress bar. It is left-aligned and
 * filled in priority order: timestamp/frame first, then the frame rate and
 * state, then bitrates and finally codecs, each only while it fits. */
static void
preview_video_info_line (double duration, double ts, int width, char *info, size_t info_size)
{
    char timebuf[64];
    char framebuf[32];
    char statebuf[32];
    char fieldbuf[48];
    int total_sec = (int) duration;
    int cur_sec = (int) ts;
    int total_cs = (int) ((duration - (double) total_sec) * 100.0);
    int cur_cs = (int) ((ts - (double) cur_sec) * 100.0);
    int len;

    /* Briefly show the playback hotkeys when a video starts. */
    if (preview_hint_frames > 0)
    {
        const char *extra[] = { " c:convert", " f:view", NULL };
        int i;

        g_snprintf (info, info_size, "%s", PREVIEW_VIDEO_HINT);
        /* extra keys are only listed when there is room for them */
        for (i = 0; extra[i] != NULL; i++)
            if ((int) strlen (info) + (int) strlen (extra[i]) <= width)
                g_strlcat (info, extra[i], info_size);
        return;
    }

    if (total_cs > 99)
        total_cs = 99;
    if (cur_cs > 99)
        cur_cs = 99;

    g_snprintf (timebuf, sizeof (timebuf), "%02d:%02d.%02d/%02d:%02d.%02d",
                cur_sec / 60, cur_sec % 60, cur_cs, total_sec / 60, total_sec % 60, total_cs);
    g_snprintf (framebuf, sizeof (framebuf), "f%06d",
                (preview_video_frame_duration > 0.0)
                    ? (int) (ts / preview_video_frame_duration + 0.5) : 0);

    g_snprintf (info, info_size, "%s %s", timebuf, framebuf);
    len = (int) strlen (info);

    /* playback state and measured frame rate */
    if (preview_video_paused)
        g_snprintf (statebuf, sizeof (statebuf), "PAUSE");
    else
        g_snprintf (statebuf, sizeof (statebuf), "%.1ffps", preview_fps_value);
    if (preview_video_speed != 1.0)
    {
        char speedbuf[16];

        g_snprintf (speedbuf, sizeof (speedbuf), " %0.1fx", preview_video_speed);
        g_strlcat (statebuf, speedbuf, sizeof (statebuf));
    }
    preview_append_field (info, info_size, width, &len, statebuf);

    /* bitrates */
    if (preview_video_bitrate > 0.0)
    {
        char bbuf[32];

        preview_format_bitrate (preview_video_bitrate, bbuf, sizeof (bbuf));
        g_snprintf (fieldbuf, sizeof (fieldbuf), "v%s", bbuf);
        preview_append_field (info, info_size, width, &len, fieldbuf);
    }
    if (preview_audio_bitrate > 0.0)
    {
        char bbuf[32];

        preview_format_bitrate (preview_audio_bitrate, bbuf, sizeof (bbuf));
        g_snprintf (fieldbuf, sizeof (fieldbuf), "a%s", bbuf);
        preview_append_field (info, info_size, width, &len, fieldbuf);
    }

    /* codecs last, and no lone audio codec without the video one */
    if (preview_video_codec[0] != '\0')
    {
        int before = len;

        g_snprintf (fieldbuf, sizeof (fieldbuf), "v:%s", preview_video_codec);
        preview_append_field (info, info_size, width, &len, fieldbuf);
        if (len == before)
            return;
    }
    if (preview_audio_codec[0] != '\0')
    {
        g_snprintf (fieldbuf, sizeof (fieldbuf), "a:%s", preview_audio_codec);
        preview_append_field (info, info_size, width, &len, fieldbuf);
    }
}

static void
preview_video_caption (const char *fname, int width, double duration, double ts,
                       char *caption, size_t caption_size, int *bar_offset, int *bar_width)
{
    char pctbuf[32];
    char bar[512];
    int fname_len = (int) strlen (fname);
    int fname_used;
    int pct_len;
    int overhead;
    int total_sec = (int) duration;
    int pct = (total_sec > 0) ? (int) (ts / duration * 100.0) : 0;
    int filled;
    int i;

    g_snprintf (pctbuf, sizeof (pctbuf), "%d%%", pct);
    pct_len = (int) strlen (pctbuf);
    overhead = pct_len + 4;
    *bar_width = width - overhead - fname_len;

    if (*bar_width < PREVIEW_VIDEO_BAR_MIN)
    {
        /* Drop the percentage to keep a usable bar. */
        pctbuf[0] = '\0';
        overhead = 3;
        *bar_width = width - overhead - fname_len;
    }

    fname_used = fname_len;
    if (fname_used > width - overhead - PREVIEW_VIDEO_BAR_MIN)
        fname_used = width - overhead - PREVIEW_VIDEO_BAR_MIN;
    if (fname_used < 0)
        fname_used = 0;

    *bar_width = width - overhead - fname_used;
    if (*bar_width < 1)
        *bar_width = 1;
    if (*bar_width > (int) sizeof (bar) - 1)
        *bar_width = (int) sizeof (bar) - 1;

    filled = (*bar_width * pct) / 100;
    for (i = 0; i < *bar_width; i++)
    {
        if (i < filled)
            bar[i] = '=';
        else if (i == filled && filled < *bar_width)
            bar[i] = '>';
        else
            bar[i] = ' ';
    }
    bar[*bar_width] = '\0';

    if (pctbuf[0] != '\0')
        g_snprintf (caption, caption_size, "%.*s [%s] %s", fname_used, fname, bar, pctbuf);
    else
        g_snprintf (caption, caption_size, "%.*s [%s]", fname_used, fname, bar);
    *bar_offset = fname_used + 2;
}

static void
preview_pending_clear (void)
{
    MC_PTR_FREE (preview_pending_path);
    preview_pending_time = 0;
}

static void
preview_cached_clear (void)
{
    MC_PTR_FREE (preview_cached_path);
    MC_PTR_FREE (preview_cached_data);
    preview_cached_kind = 0;
    preview_cached_lines = 0;
    preview_cached_width = 0;
    preview_cached_height = 0;
}

void
preview_render (void)
{
    WPanel *panel;
    WPanel *source_panel;
    Widget *w;
    const file_entry_t *fe;
    vfs_path_t *vpath;
    char *path;
    int width;
    int height;
    int x, y;
    int i;

    if (right_panel == NULL)
    {
        preview_pending_clear ();
        return;
    }

    if (preview_hidden)
        return;

    if (!preview_enabled)
    {
        preview_pending_clear ();
        preview_video_stream_stop ();
        preview_animating = FALSE;
        preview_restore_panel ();
        return;
    }

    panel = right_panel;
    source_panel = (left_panel != NULL) ? left_panel : right_panel;
    w = WIDGET (panel);
    if (!widget_get_state (w, WST_VISIBLE))
    {
        preview_pending_clear ();
        return;
    }

    // Hide preview when the right pane is selected; restore when back on the left pane.
    if (widget_get_state (w, WST_FOCUSED))
    {
        preview_pending_clear ();
        preview_video_stream_stop ();
        preview_animating = FALSE;
        preview_restore_panel ();
        return;
    }

    fe = panel_current_entry (source_panel);
    if (fe == NULL)
    {
        preview_pending_clear ();
        preview_restore_panel ();
        return;
    }

    if (!preview_is_supported (fe->fname->str))
    {
        preview_pending_clear ();
        /* Drop the cached preview: returning to the previous file should
         * start over (and video playback restart from the beginning). */
        preview_cached_clear ();
        preview_video_stream_stop ();
        preview_animating = FALSE;
        preview_restore_panel ();
        return;
    }

    if (preview_fullscreen)
    {
        width = COLS;
        height = LINES - 3;  // leave room for the info line, progress bar and menu bar
        x = 0;
        y = 0;
    }
    else
    {
        int outer_w, outer_h, outer_x, outer_y;
        int i;

        width = w->rect.cols - 4;
        height = w->rect.lines / 2 - 4;  // preview occupies the bottom half
        if (width < 10 || height < 1)
        {
            preview_pending_clear ();
            preview_restore_panel ();
            return;
        }

        outer_w = width + 2;
        outer_h = height + 4;  // image + info line + progress bar + borders
        outer_x = w->rect.x + (w->rect.cols - outer_w) / 2;
        outer_y = w->rect.y + w->rect.lines - outer_h;

        x = outer_x + 1;
        y = outer_y + 1;

        // draw border around the preview pane (the overlay keeps it intact)
        if (!preview_overlay_active)
        {
            SLtt_goto_rc (outer_y, outer_x);
            SLtt_write_string ("+");
            for (i = 0; i < outer_w - 2; i++)
                SLtt_write_string ("-");
            SLtt_write_string ("x");
            SLtt_goto_rc (outer_y + outer_h - 1, outer_x);
            SLtt_write_string ("+");
            for (i = 0; i < outer_w - 2; i++)
                SLtt_write_string ("-");
            SLtt_write_string ("+");
            for (i = 1; i < outer_h - 1; i++)
            {
                SLtt_goto_rc (outer_y + i, outer_x);
                SLtt_write_string ("|");
                SLtt_goto_rc (outer_y + i, outer_x + outer_w - 1);
                SLtt_write_string ("|");
            }
        }
    }

    vpath = vfs_path_append_new (source_panel->cwd_vpath, fe->fname->str, (char *) NULL);
    path = vfs_path_to_str_flags (vpath, 0, VPF_NONE);

    if (preview_cached_path != NULL && strcmp (preview_cached_path, path) != 0)
    {
        /* Moved to another file: drop the old preview so that returning to it
         * regenerates it (video playback restarts from the beginning). */
        delete_hook (&idle_hook, preview_video_hook);
        preview_video_stream_stop ();
        preview_animating = FALSE;
        preview_cached_clear ();
    }

    {
        gboolean same_file = (preview_cached_path != NULL && strcmp (preview_cached_path, path) == 0);
        gboolean new_selection = (!same_file || preview_cached_width != width
                                  || preview_cached_height != height);

        if (new_selection && !same_file)
        {
            /* The selection moved: wait for it to settle before generating a new
             * preview, so scrolling through the list doesn't spawn a helper
             * process for every file passed through. */
            gint64 now = g_get_monotonic_time ();

            if (preview_pending_path == NULL || strcmp (preview_pending_path, path) != 0)
            {
                preview_pending_clear ();
                preview_pending_path = g_strdup (path);
                preview_pending_time = now;
            }

            if (now - preview_pending_time < PREVIEW_SELECTION_DELAY_US)
            {
                vfs_path_free (vpath, TRUE);
                g_free (path);
                return;
            }
        }

        preview_pending_clear ();

        if (new_selection)
            preview_generate (path, width, height);

        if (preview_is_video (fe->fname->str) && terminal_supports_sixel () && preview_video_duration > 0.0)
        {
            /* Keep the frame loop running for as long as the animation is alive. The
             * frame read inside the idle hook applies its own timeout to every frame. */
            if (preview_animating || new_selection)
            {
                if (new_selection)
                {
                    preview_video_stream_failed = FALSE;
                    if (!same_file)
                    {
                        preview_video_paused = FALSE;
                        preview_video_step = 0;
                        preview_video_speed = 1.0;
                        preview_hint_frames = 8;
                        preview_video_current_ts = 0.0;
                    }
                    {
                        int cell_w, cell_h;

                        preview_cell_pixels (&cell_w, &cell_h);
                        preview_video_stream_start (path, width * cell_w, height * cell_h,
                                                    preview_video_current_ts);
                        preview_last_frame_time = 0;
                    }
                }
                preview_animating = TRUE;
                if (!hook_present (idle_hook, preview_video_hook))
                    add_hook (&idle_hook, preview_video_hook, NULL);
            }
            else
            {
                delete_hook (&idle_hook, preview_video_hook);
                preview_video_stream_stop ();
                preview_animating = FALSE;
            }
        }
        else
        {
            delete_hook (&idle_hook, preview_video_hook);
            preview_video_stream_stop ();
            preview_animating = FALSE;
        }
    }

    vfs_path_free (vpath, TRUE);
    g_free (path);

    // hide the cursor while redrawing to reduce flicker
    SLtt_set_cursor_visibility (0);

    /* A sixel image is opaque and covers the whole content area, so clearing
     * first would only flash the old image away. Clear only for text. */
    if (preview_cached_kind != 1 || preview_cached_data == NULL)
    {
        // clear region
        for (i = 0; i < height; i++)
        {
            SLtt_goto_rc (y + i, x);
            {
                char spaces[256];
                int j;
                for (j = 0; j < width && j < (int) sizeof (spaces) - 1; j++)
                    spaces[j] = ' ';
                spaces[j] = '\0';
                SLtt_write_string (spaces);
            }
        }
    }

    if (preview_cached_kind == 1 && preview_cached_data != NULL
        && (preview_generation != preview_drawn_generation || !preview_overlay_active))
    {
        /* Synchronized output (DECSET 2026): terminals that support it present
         * the frame atomically instead of painting the sixel while it is still
         * being received. Unsupported terminals ignore the mode. */
        SLtt_write_string ("\033[?2026h");
        SLtt_goto_rc (y, x);
        /* SLtt_write_string() parses the payload byte by byte, which is very
         * slow for a whole sixel frame; write the image directly instead. */
        SLtt_flush_output ();
        {
            size_t sixel_len = strlen (preview_cached_data);
            ssize_t wr = write (STDOUT_FILENO, preview_cached_data, sixel_len);

            (void) wr;
        }
        SLtt_write_string ("\033[?2026l");
        preview_drawn_generation = preview_generation;
    }
    else if (preview_cached_kind == 2 && preview_cached_data != NULL)
    {
        char *p = preview_cached_data;
        char line[512];
        int row = 0;
        while (row < height && p != NULL && *p != '\0')
        {
            char *nl = strchr (p, '\n');
            size_t len;
            int j, outpos = 0;

            if (nl != NULL)
                len = (size_t) (nl - p);
            else
                len = strlen (p);
            if (len > sizeof (line) - 1)
                len = sizeof (line) - 1;
            memcpy (line, p, len);
            line[len] = '\0';

            SLtt_goto_rc (y + row, x);
            // sanitize
            for (j = 0; line[j] != '\0' && outpos < width; j++)
            {
                unsigned char c = (unsigned char) line[j];
                if (c == '\t')
                    c = ' ';
                if (c < 32 || c == 127)
                    c = '.';
                // crude: write char
                {
                    char tmp[2] = { (char) c, '\0' };
                    SLtt_write_string (tmp);
                }
                outpos++;
            }
            // pad
            while (outpos < width)
            {
                SLtt_write_string (" ");
                outpos++;
            }
            row++;

            if (nl != NULL)
                p = nl + 1;
            else
                break;
        }
        // fill remaining rows
        while (row < height)
        {
            int k;
            SLtt_goto_rc (y + row, x);
            for (k = 0; k < width; k++)
                SLtt_write_string (" ");
            row++;
        }
    }

    if (preview_fullscreen)
    {
        /* Info line, progress bar, then the viewer-style menu bar. */
        char infoline[512];
        char caption[512];
        char rowbuf[1024];
        int len;
        int bar_offset;
        int bar_width;
        WRect bar_rect = { LINES - 1, 0, 1, COLS };

        if (preview_is_video (fe->fname->str) && terminal_supports_sixel ())
        {
            preview_video_info_line (preview_video_duration, preview_video_current_ts,
                                     COLS, infoline, sizeof (infoline));
            preview_video_caption (fe->fname->str, COLS, preview_video_duration,
                                   preview_video_current_ts, caption, sizeof (caption),
                                   &bar_offset, &bar_width);
        }
        else
        {
            infoline[0] = '\0';
            caption[0] = '\0';
        }

        g_snprintf (rowbuf, sizeof (rowbuf), "%s  %s", fe->fname->str, infoline);
        len = (int) strlen (rowbuf);
        for (i = len; i < COLS && i < (int) sizeof (rowbuf) - 1; i++)
            rowbuf[i] = ' ';
        rowbuf[i] = '\0';
        SLtt_goto_rc (LINES - 2, 0);
        SLtt_write_string (rowbuf);

        len = (int) strlen (caption);
        for (i = 0; i < COLS && i < (int) sizeof (rowbuf) - 1; i++)
            rowbuf[i] = (i < len) ? caption[i] : '-';
        rowbuf[i] = '\0';
        SLtt_goto_rc (LINES - 3, 0);
        SLtt_write_string (rowbuf);

        widget_set_size_rect (WIDGET (preview_fullscreen_bar ()), &bar_rect);
        {
            WButtonBar *bb = preview_fullscreen_bar ();

            /* no owner group, so widget_draw() would skip it */
            WIDGET (bb)->callback (WIDGET (bb), NULL, MSG_DRAW, 0, NULL);
        }
        tty_refresh ();
    }
    else
    {
        // info line above the progress bar: timestamp, frame number, playback state
        {
            char infoline[512];
            int info_len;

            if (preview_is_video (fe->fname->str) && terminal_supports_sixel ())
                preview_video_info_line (preview_video_duration, preview_video_current_ts,
                                         width, infoline, sizeof (infoline));
            else
                infoline[0] = '\0';
            info_len = (int) strlen (infoline);
            for (i = info_len; i < width && i < (int) sizeof (infoline) - 1; i++)
                infoline[i] = ' ';
            infoline[i] = '\0';
            SLtt_goto_rc (y + height, x);
            SLtt_write_string (infoline);
        }

        // draw the file name as a caption at the bottom of the preview pane
        if (fe != NULL)
        {
            char caption[512];
            char caprow[1024];
            int cap_len;
            int row_len;

            if (preview_is_video (fe->fname->str) && terminal_supports_sixel ())
            {
                int bar_offset, bar_width;

                preview_video_caption (fe->fname->str, width, preview_video_duration,
                                       preview_video_current_ts, caption, sizeof (caption),
                                       &bar_offset, &bar_width);
            }
            else
                g_snprintf (caption, sizeof (caption), "%s", fe->fname->str);

            cap_len = (int) strlen (caption);
            for (i = 0; i < width && i < (int) sizeof (caprow) - 1; i++)
                caprow[i] = (i < cap_len) ? caption[i] : '-';
            caprow[i] = '\0';
            row_len = i;

            if (row_len > 0)
            {
                SLtt_goto_rc (y + height + 1, x);
                SLtt_write_string (caprow);
            }
        }
    }

    preview_overlay_active = TRUE;
    SLtt_set_cursor_visibility (1);
    SLtt_flush_output ();
}

/* --------------------------------------------------------------------------------------------- */

static cb_ret_t
panel_callback (Widget *w, Widget *sender, widget_msg_t msg, int parm, void *data)
{
    WPanel *panel = PANEL (w);
    WDialog *h = DIALOG (w->owner);
    WButtonBar *bb;

    switch (msg)
    {
    case MSG_INIT:
        // subscribe to "history_load" event
        mc_event_add (h->event_group, MCEVENT_HISTORY_LOAD, panel_load_history, w, NULL);
        // subscribe to "history_save" event
        mc_event_add (h->event_group, MCEVENT_HISTORY_SAVE, panel_save_history, w, NULL);
        return MSG_HANDLED;

    case MSG_DRAW:
        // Repaint everything, including frame and separator
        if (panel == right_panel)
            preview_overlay_active = FALSE;
        widget_erase (w);
        show_dir (panel);
        panel_print_header (panel);
        adjust_top_file (panel);
        paint_dir (panel);
        mini_info_separator (panel);
        display_mini_info (panel);
        panel->dirty = FALSE;
        return MSG_HANDLED;

    case MSG_FOCUS:
        state_mark = -1;
        current_panel = panel;

        if (panel == right_panel)
        {
            // Hide preview while the right pane is active.
            preview_video_stream_stop ();
            preview_animating = FALSE;
            preview_restore_panel ();
        }

        if (mc_chdir (panel->cwd_vpath) != 0)
        {
            char *cwd;

            cwd = vfs_path_to_str_flags (panel->cwd_vpath, 0, VPF_STRIP_PASSWORD);
            cd_error_message (cwd);
            g_free (cwd);
        }
#ifdef ENABLE_SUBSHELL
        else
            subshell_chdir (panel->cwd_vpath);
#endif

        update_xterm_title_path ();
        update_terminal_cwd ();
        select_item (panel);

        bb = buttonbar_find (h);
        midnight_set_buttonbar (bb);
        // Force buttonbar redraw. Required if other panel is not in the list mode.
        widget_draw (WIDGET (bb));

        if (panel != right_panel)
            mc_refresh ();

        return MSG_HANDLED;

    case MSG_UNFOCUS:
        // Janne: look at this for the multiple panel options
        stop_search (panel);
        unselect_item (panel);
        return MSG_HANDLED;

    case MSG_KEY:
        return panel_key (panel, parm);

    case MSG_ACTION:
        return panel_execute_cmd (panel, parm);

    case MSG_DESTROY:
        vfs_stamp_path (panel->cwd_vpath);
        // unsubscribe from "history_load" event
        mc_event_del (h->event_group, MCEVENT_HISTORY_LOAD, panel_load_history, w);
        // unsubscribe from "history_save" event
        mc_event_del (h->event_group, MCEVENT_HISTORY_SAVE, panel_save_history, w);
        panel_destroy (panel);
        free_my_statfs ();
        return MSG_HANDLED;

    default:
        return widget_default_callback (w, sender, msg, parm, data);
    }
}

/* --------------------------------------------------------------------------------------------- */
/*                                     */
/* Panel mouse events support routines */
/*                                     */

static void
mouse_toggle_mark (WPanel *panel)
{
    const file_entry_t *fe;

    fe = panel_current_entry (panel);
    if (fe != NULL)
    {
        do_mark_file (panel, MARK_DONT_MOVE);
        mouse_marking = fe->f.marked != 0;
        mouse_mark_panel = current_panel;
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
mouse_set_mark (WPanel *panel)
{
    if (mouse_mark_panel == panel)
    {
        const file_entry_t *fe;

        fe = panel_current_entry (panel);
        if (fe != NULL)
        {
            if (mouse_marking && fe->f.marked == 0)
                do_mark_file (panel, MARK_DONT_MOVE);
            else if (!mouse_marking && fe->f.marked != 0)
                do_mark_file (panel, MARK_DONT_MOVE);
        }
    }
}

/* --------------------------------------------------------------------------------------------- */

static void
mark_if_marking (WPanel *panel, const mouse_event_t *event, int previous_current)
{
    if ((event->buttons & GPM_B_RIGHT) == 0)
        return;

    if (event->msg == MSG_MOUSE_DOWN)
        mouse_toggle_mark (panel);
    else
    {
        int pcurr, curr1, curr2;

        pcurr = panel->current;
        curr1 = MIN (previous_current, panel->current);
        curr2 = MAX (previous_current, panel->current);

        for (; curr1 <= curr2; curr1++)
        {
            panel->current = curr1;
            mouse_set_mark (panel);
        }

        panel->current = pcurr;
    }
}

/* --------------------------------------------------------------------------------------------- */
/** Determine which column was clicked, and sort the panel on
 * that column, or reverse sort on that column if already
 * sorted on that column.
 */

static void
mouse_sort_col (WPanel *panel, int x)
{
    int i = 0;
    GSList *format;
    const char *lc_sort_name = NULL;
    panel_field_t *col_sort_format = NULL;

    const int sort_indicator_width =
        panel->sort_info.reverse ? panel_sort_up_indicator_width : panel_sort_down_indicator_width;

    // Clicking the sort order indicator itself should reverse the current sort order
    if (x >= 2 && x < 2 + sort_indicator_width)
    {
        panel->sort_info.reverse = !panel->sort_info.reverse;
        panel_set_sort_order (panel, panel->sort_field);
        return;
    }

    for (format = panel->format; format != NULL; format = g_slist_next (format))
    {
        format_item_t *fi = (format_item_t *) format->data;

        i += fi->field_len;
        if (x < i + 1)
        {
            // found column
            lc_sort_name = fi->title;
            break;
        }
    }

    if (lc_sort_name == NULL)
        return;

    for (i = 0; panel_fields[i].id != NULL; i++)
    {
        const char *title;

        title = panel_get_title_without_hotkey (panel_fields[i].title_hotkey);
        if (panel_fields[i].sort_routine != NULL && strcmp (title, lc_sort_name) == 0)
        {
            col_sort_format = &panel_fields[i];
            break;
        }
    }

    if (col_sort_format != NULL)
    {
        if (panel->sort_field == col_sort_format)
            // reverse the sort if clicked column is already the sorted column
            panel->sort_info.reverse = !panel->sort_info.reverse;
        else
            // new sort is forced to be ascending
            panel->sort_info.reverse = FALSE;

        panel_set_sort_order (panel, col_sort_format);
    }
}

/* --------------------------------------------------------------------------------------------- */

static int
panel_mouse_is_on_item (const WPanel *panel, int y, int x)
{
    int lines, col_width, col;

    if (y < 0)
        return MOUSE_UPPER_FILE_LIST;

    lines = panel_lines (panel);
    if (y >= lines)
        return MOUSE_BELOW_FILE_LIST;

    col_width = (CONST_WIDGET (panel)->rect.cols - 2) / panel->list_cols;
    // column where mouse is
    col = x / col_width;

    y += panel->top + lines * col;

    // are we below or in the next column of last file?
    if (y >= panel->dir.len)
        return MOUSE_AFTER_LAST_FILE;

    // we are on item of the file file; return an index to select a file
    return y;
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_mouse_callback (Widget *w, mouse_msg_t msg, mouse_event_t *event)
{
    WPanel *panel = PANEL (w);
    gboolean is_active;

    is_active = widget_is_active (w);

    switch (msg)
    {
    case MSG_MOUSE_DOWN:
        if (the_cmdline != NULL)
            input_clean (the_cmdline);

        if (panel == right_panel && preview_is_video (panel_current_entry ((left_panel != NULL) ? left_panel : right_panel)->fname->str)
            && terminal_supports_sixel ())
        {
            WPanel *source_panel = (left_panel != NULL) ? left_panel : right_panel;
            const file_entry_t *sfe = panel_current_entry (source_panel);
            int outer_w, outer_h, outer_x, outer_y;
            int width;
            int progress_row;
            int bar_x, bar_end;
            int bar_offset, bar_width;
            int rel_x;
            int pct;
            char caption[512];

            outer_w = w->rect.cols - 2;
            outer_h = w->rect.lines / 2;
            outer_x = 1;
            outer_y = w->rect.lines - outer_h;
            width = outer_w - 2;
            progress_row = w->rect.lines - 2;  // progress bar row, above the bottom border

            if (event->y == outer_y && event->x == outer_x + outer_w - 1)
            {
                preview_toggle ();
                event->result.abort = TRUE;
                panel->dirty = FALSE;
                return;
            }

            if (event->y >= outer_y)
            {
                // locate the [====>    ] bar inside the caption row
                preview_video_caption (sfe->fname->str, width, preview_video_duration,
                                       preview_video_current_ts, caption, sizeof (caption),
                                       &bar_offset, &bar_width);
                bar_x = outer_x + 1 + bar_offset;
                bar_end = bar_x + bar_width;

                if (bar_x < outer_x + 1)
                    bar_x = outer_x + 1;
                if (bar_end > outer_x + 1 + width)
                    bar_end = outer_x + 1 + width;

                if (event->y == progress_row && bar_end > bar_x
                    && event->x >= bar_x && event->x < bar_end)
                {
                    rel_x = event->x - bar_x;
                    pct = (bar_end - bar_x > 1) ? (rel_x * 100) / (bar_end - bar_x - 1) : 0;

                    if (preview_video_duration > 0.0)
                        preview_video_seek (preview_video_duration * pct / 100.0);

                    // prevent default handling
                    event->result.abort = FALSE;
                    panel->dirty = FALSE;
                    return;
                }

                // consume any click in the preview pane to avoid leaking escape codes
                if (the_cmdline != NULL)
                    input_clean (the_cmdline);
                event->result.abort = TRUE;
                panel->dirty = FALSE;
                return;
            }
        }

        if (event->y == 0)
        {
            // top frame
            if (event->x == 1)
                // "<" button
                directory_history_prev (panel);
            else if (event->x == w->rect.cols - 2)
                // ">" button
                directory_history_next (panel);
            else if (event->x >= w->rect.cols - 5 && event->x <= w->rect.cols - 3)
                // "^" button
                directory_history_list (panel);
            else if (event->x == w->rect.cols - 6)
                // "." button show/hide hidden files
                send_message (filemanager, NULL, MSG_ACTION, CK_ShowHidden, NULL);
            else
            {
                // no other events on 1st line, return MOU_UNHANDLED
                event->result.abort = TRUE;
                // avoid extra panel redraw
                panel->dirty = FALSE;
            }
            break;
        }

        if (event->y == 1)
        {
            // sort on clicked column
            mouse_sort_col (panel, event->x + 1);
            break;
        }

        if (!is_active)
            (void) change_panel ();
        MC_FALLTHROUGH;

    case MSG_MOUSE_DRAG:
    {
        int my_index;
        int previous_current;

        my_index = panel_mouse_is_on_item (panel, event->y - 2, event->x);
        previous_current = panel->current;

        switch (my_index)
        {
        case MOUSE_UPPER_FILE_LIST:
            move_up (panel);
            mark_if_marking (panel, event, previous_current);
            break;

        case MOUSE_BELOW_FILE_LIST:
            move_down (panel);
            mark_if_marking (panel, event, previous_current);
            break;

        case MOUSE_AFTER_LAST_FILE:
            break;  // do nothing

        default:
            if (my_index != panel->current)
            {
                unselect_item (panel);
                panel->current = my_index;
                select_item (panel);
            }

            mark_if_marking (panel, event, previous_current);
            break;
        }
    }
    break;

    case MSG_MOUSE_UP:
        break;

    case MSG_MOUSE_CLICK:
        if ((event->count & GPM_DOUBLE) != 0 && (event->buttons & GPM_B_LEFT) != 0
            && panel_mouse_is_on_item (panel, event->y - 2, event->x) >= 0)
            do_enter (panel);
        break;

    case MSG_MOUSE_MOVE:
        break;

    case MSG_MOUSE_SCROLL_UP:
        if (is_active)
        {
            if (panels_options.mouse_move_pages && panel->top > 0)
                prev_page (panel);
            else  // We are in first page
                move_up (panel);
        }
        break;

    case MSG_MOUSE_SCROLL_DOWN:
        if (is_active)
        {
            if (panels_options.mouse_move_pages
                && panel->top + panel_items (panel) < panel->dir.len)
                next_page (panel);
            else  // We are in last page
                move_down (panel);
        }
        break;

    default:
        break;
    }

    if (panel->dirty)
        widget_draw (w);
}

/* --------------------------------------------------------------------------------------------- */

static void
reload_panelized (WPanel *panel)
{
    int i, j;
    dir_list *list = &panel->dir;

    // refresh current VFS directory required for vfs_path_from_str()
    (void) mc_chdir (panel->cwd_vpath);

    for (i = 0, j = 0; i < list->len; i++)
    {
        vfs_path_t *vpath;

        vpath = vfs_path_from_str (list->list[i].fname->str);
        if (mc_lstat (vpath, &list->list[i].st) != 0)
            g_string_free (list->list[i].fname, TRUE);
        else
        {
            if (j != i)
                list->list[j] = list->list[i];
            j++;
        }
        vfs_path_free (vpath, TRUE);
    }
    if (j == 0)
        dir_list_init (list);
    else
        list->len = j;

    recalculate_panel_summary (panel);

    if (panel != current_panel)
        (void) mc_chdir (current_panel->cwd_vpath);
}

/* --------------------------------------------------------------------------------------------- */

static void
update_one_panel_widget (WPanel *panel, panel_update_flags_t flags, const char *current_file)
{
    gboolean free_pointer;
    char *my_current_file = NULL;

    if ((flags & UP_RELOAD) != 0)
    {
        panel->is_panelized = FALSE;
        mc_setctl (panel->cwd_vpath, VFS_SETCTL_FLUSH, NULL);
        memset (&(panel->dir_stat), 0, sizeof (panel->dir_stat));
    }

    // If current_file == -1 (an invalid pointer) then preserve current
    free_pointer = current_file == UP_KEEPSEL;

    if (free_pointer)
    {
        const file_entry_t *fe;

        fe = panel_current_entry (panel);
        if (fe != NULL)
            my_current_file = g_strndup (fe->fname->str, fe->fname->len);
        current_file = my_current_file;
    }

    if (panel->is_panelized)
        reload_panelized (panel);
    else
        panel_reload (panel);

    panel_set_current_by_name (panel, current_file);
    panel->dirty = TRUE;

    if (free_pointer)
        g_free (my_current_file);
}

/* --------------------------------------------------------------------------------------------- */

static void
update_one_panel (int which, panel_update_flags_t flags, const char *current_file)
{
    if (get_panel_type (which) == view_listing)
    {
        WPanel *panel;

        panel = PANEL (get_panel_widget (which));
        if (panel->is_panelized)
            flags &= ~UP_RELOAD;
        update_one_panel_widget (panel, flags, current_file);
    }
}

/* --------------------------------------------------------------------------------------------- */

/* event callback */
static gboolean
event_update_panels (const gchar *event_group_name, const gchar *event_name, gpointer init_data,
                     gpointer data)
{
    (void) event_group_name;
    (void) event_name;
    (void) init_data;
    (void) data;

    update_panels (UP_RELOAD, UP_KEEPSEL);

    return TRUE;
}

/* --------------------------------------------------------------------------------------------- */

/* event callback */
static gboolean
panel_save_current_file_to_clip_file (const gchar *event_group_name, const gchar *event_name,
                                      gpointer init_data, gpointer data)
{
    (void) event_group_name;
    (void) event_name;
    (void) init_data;
    (void) data;

    if (current_panel->marked == 0)
    {
        const file_entry_t *fe;

        fe = panel_current_entry (current_panel);
        if (fe != NULL)
            mc_event_raise (MCEVENT_GROUP_CORE, "clipboard_text_to_file",
                            (gpointer) fe->fname->str);
    }
    else
    {
        int i;
        gboolean first = TRUE;
        char *flist = NULL;

        for (i = 0; i < current_panel->dir.len; i++)
        {
            const file_entry_t *fe = &current_panel->dir.list[i];

            if (fe->f.marked != 0)
            {  // Skip the unmarked ones
                if (first)
                {
                    flist = g_strndup (fe->fname->str, fe->fname->len);
                    first = FALSE;
                }
                else
                {
                    // Add empty lines after the file
                    char *tmp;

                    tmp = g_strconcat (flist, "\n", fe->fname->str, (char *) NULL);
                    g_free (flist);
                    flist = tmp;
                }
            }
        }

        mc_event_raise (MCEVENT_GROUP_CORE, "clipboard_text_to_file", (gpointer) flist);
        g_free (flist);
    }
    return TRUE;
}

/* --------------------------------------------------------------------------------------------- */

static vfs_path_t *
panel_recursive_cd_to_parent (const vfs_path_t *vpath)
{
    vfs_path_t *cwd_vpath;

    cwd_vpath = vfs_path_clone (vpath);

    while (mc_chdir (cwd_vpath) < 0)
    {
        const char *panel_cwd_path;
        vfs_path_t *tmp_vpath;

        // check if path contains only '/'
        panel_cwd_path = vfs_path_as_str (cwd_vpath);
        if (panel_cwd_path != NULL && IS_PATH_SEP (panel_cwd_path[0]) && panel_cwd_path[1] == '\0')
        {
            vfs_path_free (cwd_vpath, TRUE);
            return NULL;
        }

        tmp_vpath = vfs_path_vtokens_get (cwd_vpath, 0, -1);
        vfs_path_free (cwd_vpath, TRUE);
        cwd_vpath =
            vfs_path_build_filename (PATH_SEP_STR, vfs_path_as_str (tmp_vpath), (char *) NULL);
        vfs_path_free (tmp_vpath, TRUE);
    }

    return cwd_vpath;
}

/* --------------------------------------------------------------------------------------------- */

static void
panel_dir_list_callback (dir_list_cb_state_t state, void *data)
{
    static int count = 0;

    (void) data;

    switch (state)
    {
    case DIR_OPEN:
        count = 0;
        break;

    case DIR_READ:
        count++;
        if ((count & 15) == 0)
            rotate_dash (TRUE);
        break;

    case DIR_CLOSE:
        rotate_dash (FALSE);
        break;

    default:
        g_assert_not_reached ();
    }
}

/* --------------------------------------------------------------------------------------------- */
/*** public functions ****************************************************************************/
/* --------------------------------------------------------------------------------------------- */

file_entry_t *
panel_current_entry (const WPanel *panel)
{
    file_entry_t *fe;

    if (panel->dir.len == 0 || panel->current < 0 || panel->current >= panel->dir.len)
        return NULL;

    fe = &(panel->dir.list[panel->current]);

    return fe->fname == NULL ? NULL : fe;
}

/* --------------------------------------------------------------------------------------------- */

void
panel_set_current_by_name (WPanel *panel, const char *name)
{
    int i;
    char *subdir;

    if (panel->dir.len == 0)
    {
        panel_set_current (panel, -1);
        return;
    }

    if (name == NULL)
    {
        panel_set_current (panel, 0);
        return;
    }

    /* We only want the last component of the directory,
     * and from this only the name without suffix.
     * Cut prefix if the panel is not panelized */
    if (panel->is_panelized)
        subdir = vfs_strip_suffix_from_filename (name);
    else
        subdir = vfs_strip_suffix_from_filename (x_basename (name));

    /* Search that subdir or filename without prefix (if not panelized panel),
       make it current if found */
    for (i = 0; i < panel->dir.len; i++)
        if (strcmp (subdir, panel->dir.list[i].fname->str) == 0)
        {
            panel_set_current (panel, i);
            g_free (subdir);
            return;
        }

    // Make current near the filee that is missing
    if (panel->current >= panel->dir.len)
        panel_set_current (panel, panel->dir.len - 1);
    g_free (subdir);

    select_item (panel);
}

/* --------------------------------------------------------------------------------------------- */

void
panel_clean_dir (WPanel *panel)
{
    panel->top = 0;
    panel->current = 0;
    panel->marked = 0;
    panel->dirs_marked = 0;
    panel->total = 0;
    panel->quick_search.active = FALSE;
    panel->is_panelized = FALSE;
    panel->dirty = TRUE;
    panel->content_shift = 0;
    panel->max_shift = 0;

    dir_list_free_list (&panel->dir);
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Set Up panel's current dir object
 *
 * @param panel panel object
 * @param path_str string contain path
 */

void
panel_set_cwd (WPanel *panel, const vfs_path_t *vpath)
{
    if (vpath != panel->cwd_vpath)  // check if new vpath is not the panel->cwd_vpath object
    {
        vfs_path_free (panel->cwd_vpath, TRUE);
        panel->cwd_vpath = vfs_path_clone (vpath);
    }
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Set Up panel's last working dir object
 *
 * @param panel panel object
 * @param path_str string contain path
 */

void
panel_set_lwd (WPanel *panel, const vfs_path_t *vpath)
{
    if (vpath != panel->lwd_vpath)  // check if new vpath is not the panel->lwd_vpath object
    {
        vfs_path_free (panel->lwd_vpath, TRUE);
        panel->lwd_vpath = vfs_path_clone (vpath);
    }
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Creatie an empty panel with specified size.
 *
 * @param panel_name name of panel for setup receiving
 * @param r panel areaa
 *
 * @return new instance of WPanel
 */

WPanel *
panel_sized_empty_new (const char *panel_name, const WRect *r)
{
    WPanel *panel;
    Widget *w;
    char *section;
    int i, err;

    panel = g_new0 (WPanel, 1);
    w = WIDGET (panel);
    widget_init (w, r, panel_callback, panel_mouse_callback);
    w->options |= WOP_SELECTABLE | WOP_TOP_SELECT;
    w->keymap = panel_map;

    panel->dir.size = DIR_LIST_MIN_SIZE;
    panel->dir.list = g_new (file_entry_t, panel->dir.size);
    panel->dir.len = 0;
    panel->dir.callback = panel_dir_list_callback;

    panel->list_cols = 1;
    panel->brief_cols = 2;
    panel->dirty = TRUE;
    panel->content_shift = 0;
    panel->max_shift = 0;

    panel->list_format = list_full;
    panel->user_format = g_strdup (DEFAULT_USER_FORMAT);

    panel->filter.flags = FILE_FILTER_DEFAULT_FLAGS;

    for (i = 0; i < LIST_FORMATS; i++)
        panel->user_status_format[i] = g_strdup (DEFAULT_USER_FORMAT);

    panel->codepage = SELECT_CHARSET_NO_TRANSLATE;

    panel->frame_size = frame_half;

    panel->quick_search.buffer = g_string_sized_new (MC_MAXFILENAMELEN);
    panel->quick_search.prev_buffer = g_string_sized_new (MC_MAXFILENAMELEN);

    panel->name = g_strdup (panel_name);
    panel->dir_history.name = g_strconcat ("Dir Hist ", panel->name, (char *) NULL);
    // directories history will be get later

    section = g_strconcat ("Temporal:", panel->name, (char *) NULL);
    if (!mc_config_has_group (mc_global.main_config, section))
    {
        g_free (section);
        section = g_strdup (panel->name);
    }
    panel_load_setup (panel, section);
    g_free (section);

    if (panel->filter.value != NULL)
    {
        gboolean case_sens = (panel->filter.flags & SELECT_MATCH_CASE) != 0;
        gboolean shell_patterns = (panel->filter.flags & SELECT_SHELL_PATTERNS) != 0;

        panel->filter.handler = mc_search_new (panel->filter.value, NULL);
        panel->filter.handler->search_type = shell_patterns ? MC_SEARCH_T_GLOB : MC_SEARCH_T_REGEX;
        panel->filter.handler->is_entire_line = TRUE;
        panel->filter.handler->is_case_sensitive = case_sens;

        // FIXME: silent check -- do not display an error message
        if (!mc_search_prepare (panel->filter.handler))
            file_filter_clear (&panel->filter);
    }

    // Load format strings
    err = set_panel_formats (panel);
    if (err != 0)
        set_panel_formats (panel);

    return panel;
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Panel creation for specified size and directory.
 *
 * @param panel_name name of panel for setup retrieving
 * @param r panel areaa
 * @param vpath working panel directory. If NULL then current directory is used
 *
 * @return new instance of WPanel
 */

WPanel *
panel_sized_with_dir_new (const char *panel_name, const WRect *r, const vfs_path_t *vpath)
{
    WPanel *panel;
    char *curdir = NULL;
    const vfs_path_element_t *path_element;

    panel = panel_sized_empty_new (panel_name, r);

    if (vpath != NULL)
    {
        curdir = vfs_get_cwd ();
        panel_set_cwd (panel, vpath);
    }
    else
    {
        vfs_setup_cwd ();
        panel->cwd_vpath = vfs_path_clone (vfs_get_raw_current_dir ());
    }

    panel_set_lwd (panel, vfs_get_raw_current_dir ());

    path_element = vfs_path_get_by_index (panel->cwd_vpath, -1);
    if (path_element->encoding != NULL)
        panel->codepage = get_codepage_index (path_element->encoding);

    if (mc_chdir (panel->cwd_vpath) != 0)
    {
        panel->codepage = SELECT_CHARSET_NO_TRANSLATE;
        vfs_setup_cwd ();
        vfs_path_free (panel->cwd_vpath, TRUE);
        panel->cwd_vpath = vfs_path_clone (vfs_get_raw_current_dir ());
    }

    // Load the default format
    if (!dir_list_load (&panel->dir, panel->cwd_vpath, panel->sort_field->sort_routine,
                        &panel->sort_info, &panel->filter))
        message (D_ERROR, MSG_ERROR, _ ("Cannot read directory contents"));

    if (panel->dir.len == 0)
        panel_set_current (panel, -1);

    // Restore old right path
    if (curdir != NULL)
    {
        vfs_path_t *tmp_vpath;
        int err;

        tmp_vpath = vfs_path_from_str (curdir);
        mc_chdir (tmp_vpath);
        vfs_path_free (tmp_vpath, TRUE);
        (void) err;
    }
    g_free (curdir);

    return panel;
}

/* --------------------------------------------------------------------------------------------- */

void
panel_reload (WPanel *panel)
{
    struct stat current_stat;
    vfs_path_t *cwd_vpath;

    if (panels_options.fast_reload && stat (vfs_path_as_str (panel->cwd_vpath), &current_stat) == 0
        && current_stat.st_ctime == panel->dir_stat.st_ctime
        && current_stat.st_mtime == panel->dir_stat.st_mtime)
        return;

    cwd_vpath = panel_recursive_cd_to_parent (panel->cwd_vpath);
    vfs_path_free (panel->cwd_vpath, TRUE);

    if (cwd_vpath == NULL)
    {
        panel->cwd_vpath = vfs_path_from_str (PATH_SEP_STR);
        panel_clean_dir (panel);
        dir_list_init (&panel->dir);
        return;
    }

    panel->cwd_vpath = cwd_vpath;
    memset (&(panel->dir_stat), 0, sizeof (panel->dir_stat));
    show_dir (panel);

    if (!dir_list_reload (&panel->dir, panel->cwd_vpath, panel->sort_field->sort_routine,
                          &panel->sort_info, &panel->filter))
        message (D_ERROR, MSG_ERROR, _ ("Cannot read directory contents"));

    panel->dirty = TRUE;

    if (panel->dir.len == 0)
        panel_set_current (panel, -1);
    else if (panel->current >= panel->dir.len)
        panel_set_current (panel, panel->dir.len - 1);

    recalculate_panel_summary (panel);
}

/* --------------------------------------------------------------------------------------------- */
/* Switches the panel to the mode specified in the format           */
/* Setting up both format and status string. Return: 0 - on success; */
/* 1 - format error; 2 - status error; 3 - errors in both formats.  */

int
set_panel_formats (WPanel *p)
{
    GSList *form;
    char *err = NULL;
    int retcode = 0;

    form = use_display_format (p, panel_format (p), &err, FALSE);

    if (err != NULL)
    {
        g_free (err);
        retcode = 1;
    }
    else
    {
        g_slist_free_full (p->format, (GDestroyNotify) format_item_free);
        p->format = form;
    }

    if (panels_options.show_mini_info)
    {
        form = use_display_format (p, mini_status_format (p), &err, TRUE);

        if (err != NULL)
        {
            g_free (err);
            retcode += 2;
        }
        else
        {
            g_slist_free_full (p->status_format, (GDestroyNotify) format_item_free);
            p->status_format = form;
        }
    }

    panel_update_cols (WIDGET (p), p->frame_size);

    if (retcode != 0)
        message (D_ERROR, _ ("Warning"),
                 _ ("User supplied format looks invalid, reverting to default."));
    if ((retcode & 0x01) != 0)
    {
        g_free (p->user_format);
        p->user_format = g_strdup (DEFAULT_USER_FORMAT);
    }
    if ((retcode & 0x02) != 0)
    {
        g_free (p->user_status_format[p->list_format]);
        p->user_status_format[p->list_format] = g_strdup (DEFAULT_USER_FORMAT);
    }

    return retcode;
}

/* --------------------------------------------------------------------------------------------- */

void
panel_set_filter (WPanel *panel, const file_filter_t *filter)
{
    MC_PTR_FREE (panel->filter.value);
    mc_search_free (panel->filter.handler);
    panel->filter.handler = NULL;

    // NULL to clear filter
    if (filter != NULL)
        panel->filter = *filter;

    reread_cmd ();
}

/* --------------------------------------------------------------------------------------------- */

/* Select current item and readjust the panel */
void
select_item (WPanel *panel)
{
    adjust_top_file (panel);

    panel->dirty = TRUE;

    execute_hooks (select_file_hook);

    mc_refresh ();
}

/* --------------------------------------------------------------------------------------------- */
/** Clears all files in the panel, used only when one file was marked */
void
unmark_files (WPanel *panel)
{
    if (panel->marked != 0)
    {
        int i;

        for (i = 0; i < panel->dir.len; i++)
            file_mark (panel, i, 0);

        panel->dirs_marked = 0;
        panel->marked = 0;
        panel->total = 0;
    }
}

/* --------------------------------------------------------------------------------------------- */
/** Recalculate the panels summary information, used e.g. when marked
   files might have been removed by an external command */

void
recalculate_panel_summary (WPanel *panel)
{
    int i;

    panel->marked = 0;
    panel->dirs_marked = 0;
    panel->total = 0;

    for (i = 0; i < panel->dir.len; i++)
        if (panel->dir.list[i].f.marked != 0)
        {
            /* do_file_mark will return immediately if newmark == oldmark.
               So we have to first unmark it to get panel's summary information
               updated. (Norbert) */
            panel->dir.list[i].f.marked = 0;
            do_file_mark (panel, i, 1);
        }
}

/* --------------------------------------------------------------------------------------------- */
/** This routine marks a file or a directory */

void
do_file_mark (WPanel *panel, int idx, int mark)
{
    if (panel->dir.list[idx].f.marked == mark)
        return;

    // Only '..' can't be marked, '.' isn't visible
    if (DIR_IS_DOTDOT (panel->dir.list[idx].fname->str))
        return;

    file_mark (panel, idx, mark);
    if (panel->dir.list[idx].f.marked != 0)
    {
        panel->marked++;

        if (S_ISDIR (panel->dir.list[idx].st.st_mode))
        {
            if (panel->dir.list[idx].f.dir_size_computed != 0)
                panel->total += (uintmax_t) panel->dir.list[idx].st.st_size;
            panel->dirs_marked++;
        }
        else
            panel->total += (uintmax_t) panel->dir.list[idx].st.st_size;

        set_colors (panel);
    }
    else
    {
        if (S_ISDIR (panel->dir.list[idx].st.st_mode))
        {
            if (panel->dir.list[idx].f.dir_size_computed != 0)
                panel->total -= (uintmax_t) panel->dir.list[idx].st.st_size;
            panel->dirs_marked--;
        }
        else
            panel->total -= (uintmax_t) panel->dir.list[idx].st.st_size;

        panel->marked--;
    }
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Changes the current directory of the panel.
 * Record change in the directory history.
 */
gboolean
panel_do_cd (WPanel *panel, const vfs_path_t *new_dir_vpath, enum cd_enum cd_type)
{
    gboolean r;

    r = panel_do_cd_int (panel, new_dir_vpath, cd_type);
    if (r)
        directory_history_add (panel, panel->cwd_vpath);
    return r;
}

/* --------------------------------------------------------------------------------------------- */

void
file_mark (WPanel *panel, int lc_index, int val)
{
    if (panel->dir.list[lc_index].f.marked != val)
    {
        panel->dir.list[lc_index].f.marked = val;
        panel->dirty = TRUE;
    }
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Find marked file starting from the given position.
 *
 * @param panel WPanel object
 * @param curent_file a staring position to get current or search next marked file
 *
 * @return pointer to the name of find file or NULL if no file found or @current_file is out of
 * range
 */

const GString *
panel_find_marked_file (const WPanel *panel, int *current_file)
{
    while (panel->dir.list[*current_file].f.marked == 0 && *current_file < panel->dir.len)
        (*current_file)++;

    return (*current_file >= panel->dir.len ? NULL : panel->dir.list[*current_file].fname);
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Get marked file clsest to the given position.
 *
 * @param panel WPanel object
 * @param curent_file a staring position to get current or closest next marked file. If there are
 *                    no marked files in @panel, @panel->current is used.
 *
 * @return pointer to the name of find file or NULL if no file found or @current_file is out of
 * range.
 */

const GString *
panel_get_marked_file (const WPanel *panel, int *current_file)
{
    const file_entry_t *fe;

    if (panel->marked != 0)
        return panel_find_marked_file (panel, current_file);

    fe = panel_current_entry (panel);

    return (fe == NULL ? NULL : fe->fname);
}

/* --------------------------------------------------------------------------------------------- */

void
panel_re_sort (WPanel *panel)
{
    char *filename;
    const file_entry_t *fe;
    int i;

    if (panel == NULL)
        return;

    fe = panel_current_entry (panel);
    if (fe == NULL)
        return;

    filename = g_strndup (fe->fname->str, fe->fname->len);
    unselect_item (panel);
    dir_list_sort (&panel->dir, panel->sort_field->sort_routine, &panel->sort_info);
    panel->current = -1;

    for (i = panel->dir.len; i != 0; i--)
        if (strcmp (panel->dir.list[i - 1].fname->str, filename) == 0)
        {
            panel->current = i - 1;
            break;
        }

    g_free (filename);
    panel->top = panel->current - panel_items (panel) / 2;
    select_item (panel);
    panel->dirty = TRUE;
}

/* --------------------------------------------------------------------------------------------- */

void
panel_set_sort_order (WPanel *panel, const panel_field_t *sort_order)
{
    if (sort_order == NULL)
        return;

    panel->sort_field = sort_order;

    // The directory is already sorted, we have to load the unsorted stuff
    if (sort_order->sort_routine == (GCompareFunc) unsorted)
    {
        const file_entry_t *fe;
        char *current_file = NULL;

        fe = panel_current_entry (panel);
        if (fe != NULL)
            current_file = g_strndup (fe->fname->str, fe->fname->len);
        panel_reload (panel);
        panel_set_current_by_name (panel, current_file);
        g_free (current_file);
    }
    panel_re_sort (panel);
}

/* --------------------------------------------------------------------------------------------- */
/**
 * Change panel encoding.
 * @param panel WPanel object
 */

void
panel_change_encoding (WPanel *panel)
{
    const char *encoding = NULL;
    char *errmsg;

    const int r = select_charset (-1, -1, panel->codepage);

    if (r == SELECT_CHARSET_CANCEL)
        return;  // Cancel

    panel->codepage = r;

    if (panel->codepage == SELECT_CHARSET_NO_TRANSLATE)
    {
        // No translation
        vfs_path_t *cd_path_vpath;

        g_free (init_translation_table (mc_global.display_codepage, mc_global.display_codepage));
        cd_path_vpath = remove_encoding_from_path (panel->cwd_vpath);
        panel_do_cd (panel, cd_path_vpath, cd_parse_command);
        show_dir (panel);
        vfs_path_free (cd_path_vpath, TRUE);
        return;
    }

    errmsg = init_translation_table (panel->codepage, mc_global.display_codepage);
    if (errmsg != NULL)
    {
        message (D_ERROR, MSG_ERROR, "%s", errmsg);
        g_free (errmsg);
        return;
    }

    encoding = get_codepage_id (panel->codepage);
    if (encoding != NULL)
    {
        vfs_path_change_encoding (panel->cwd_vpath, encoding);

        if (!panel_do_cd (panel, panel->cwd_vpath, cd_parse_command))
            cd_error_message (vfs_path_as_str (panel->cwd_vpath));
    }
}

/* --------------------------------------------------------------------------------------------- */

/**
 * Remove encode info from last path element.
 *
 */
vfs_path_t *
remove_encoding_from_path (const vfs_path_t *vpath)
{
    vfs_path_t *ret_vpath;
    GString *tmp_conv;
    int indx;

    ret_vpath = vfs_path_new (FALSE);

    tmp_conv = g_string_new ("");

    for (indx = 0; indx < vfs_path_elements_count (vpath); indx++)
    {
        GIConv converter;
        vfs_path_element_t *path_element;

        path_element = vfs_path_element_clone (vfs_path_get_by_index (vpath, indx));

        if (path_element->encoding == NULL)
        {
            vfs_path_add_element (ret_vpath, path_element);
            continue;
        }

        converter = str_crt_conv_to (path_element->encoding);
        if (converter == INVALID_CONV)
        {
            vfs_path_add_element (ret_vpath, path_element);
            continue;
        }

        MC_PTR_FREE (path_element->encoding);

        str_vfs_convert_from (converter, path_element->path, tmp_conv);

        g_free (path_element->path);
        path_element->path = g_strndup (tmp_conv->str, tmp_conv->len);

        g_string_set_size (tmp_conv, 0);

        str_close_conv (converter);
        str_close_conv (path_element->dir.converter);
        path_element->dir.converter = INVALID_CONV;
        vfs_path_add_element (ret_vpath, path_element);
    }
    g_string_free (tmp_conv, TRUE);
    return ret_vpath;
}

/* --------------------------------------------------------------------------------------------- */

/**
 * This routine reloads the directory in both panels. It tries to
 * select current_file in current_panel and other_file in other_panel.
 * If current_file == -1 then it automatically sets current_file and
 * other_file to the current files in the panels.
 *
 * If flags has the UP_ONLY_CURRENT bit toggled on, then it
 * will not reload the other panel.
 *
 * @param flags for reload panel
 * @param current_file name of the current file
 */

void
update_panels (panel_update_flags_t flags, const char *current_file)
{
    WPanel *panel;

    // first, update other panel...
    if ((flags & UP_ONLY_CURRENT) == 0)
        update_one_panel (get_other_index (), flags, UP_KEEPSEL);
    // ...then current one
    update_one_panel (get_current_index (), flags, current_file);

    if (get_current_type () == view_listing)
        panel = PANEL (get_panel_widget (get_current_index ()));
    else
        panel = PANEL (get_panel_widget (get_other_index ()));

    if (!panel->is_panelized)
        (void) mc_chdir (panel->cwd_vpath);
}

/* --------------------------------------------------------------------------------------------- */

gsize
panel_get_num_of_sortable_fields (void)
{
    gsize ret = 0, lc_index;

    for (lc_index = 0; panel_fields[lc_index].id != NULL; lc_index++)
        if (panel_fields[lc_index].is_user_choice)
            ret++;
    return ret;
}

/* --------------------------------------------------------------------------------------------- */

char **
panel_get_sortable_fields (gsize *array_size)
{
    char **ret;
    gsize lc_index, i;

    lc_index = panel_get_num_of_sortable_fields ();

    ret = g_try_new0 (char *, lc_index + 1);
    if (ret == NULL)
        return NULL;

    if (array_size != NULL)
        *array_size = lc_index;

    lc_index = 0;

    for (i = 0; panel_fields[i].id != NULL; i++)
        if (panel_fields[i].is_user_choice)
            ret[lc_index++] = g_strdup (_ (panel_fields[i].title_hotkey));

    return ret;
}

/* --------------------------------------------------------------------------------------------- */

const panel_field_t *
panel_get_field_by_id (const char *name)
{
    gsize lc_index;

    for (lc_index = 0; panel_fields[lc_index].id != NULL; lc_index++)
        if (panel_fields[lc_index].id != NULL && strcmp (name, panel_fields[lc_index].id) == 0)
            return &panel_fields[lc_index];

    return NULL;
}

/* --------------------------------------------------------------------------------------------- */

const panel_field_t *
panel_get_field_by_title_hotkey (const char *name)
{
    gsize lc_index;

    for (lc_index = 0; panel_fields[lc_index].id != NULL; lc_index++)
        if (panel_fields[lc_index].title_hotkey != NULL
            && strcmp (name, _ (panel_fields[lc_index].title_hotkey)) == 0)
            return &panel_fields[lc_index];

    return NULL;
}

/* --------------------------------------------------------------------------------------------- */

const panel_field_t *
panel_get_field_by_title (const char *name)
{
    gsize lc_index;

    for (lc_index = 0; panel_fields[lc_index].id != NULL; lc_index++)
    {
        const char *title;

        title = panel_get_title_without_hotkey (panel_fields[lc_index].title_hotkey);
        if (strcmp (title, name) == 0)
            return &panel_fields[lc_index];
    }

    return NULL;
}

/* --------------------------------------------------------------------------------------------- */

gsize
panel_get_num_of_user_possible_fields (void)
{
    gsize ret = 0, lc_index;

    for (lc_index = 0; panel_fields[lc_index].id != NULL; lc_index++)
        if (panel_fields[lc_index].use_in_user_format)
            ret++;

    return ret;
}

/* --------------------------------------------------------------------------------------------- */

char **
panel_get_user_possible_fields (gsize *array_size)
{
    char **ret;
    gsize lc_index, i;

    lc_index = panel_get_num_of_user_possible_fields ();

    ret = g_try_new0 (char *, lc_index + 1);
    if (ret == NULL)
        return NULL;

    if (array_size != NULL)
        *array_size = lc_index;

    lc_index = 0;

    for (i = 0; panel_fields[i].id != NULL; i++)
        if (panel_fields[i].use_in_user_format)
            ret[lc_index++] = g_strdup (_ (panel_fields[i].title_hotkey));

    return ret;
}

/* --------------------------------------------------------------------------------------------- */

/**
 * Restores the contents of the panel from a snapshot previously saved by
 * panel_panelize_save()
 */
void
panel_panelize_restore (void)
{
    WPanel *panel;
    int i;
    dir_list *list;
    panelized_descr_t *pdescr;
    dir_list *plist;
    gboolean panelized_same;

    if (!SELECTED_IS_PANEL)
        create_panel (MENU_PANEL_IDX, view_listing);

    panel = PANEL (get_panel_widget (MENU_PANEL_IDX));

    dir_list_clean (&panel->dir);

    if (panel->panelized_descr == NULL)
        panel->panelized_descr = panelized_descr_new ();

    pdescr = panel->panelized_descr;
    plist = &pdescr->list;

    if (pdescr->root_vpath == NULL)
        panel_panelize_change_root (panel, panel->cwd_vpath);

    if (plist->len < 1)
        dir_list_init (plist);
    else if (plist->len > panel->dir.size)
        dir_list_grow (&panel->dir, plist->len - panel->dir.size);

    list = &panel->dir;
    list->len = plist->len;

    panelized_same = vfs_path_equal (pdescr->root_vpath, panel->cwd_vpath);

    for (i = 0; i < plist->len; i++)
    {
        if (panelized_same || DIR_IS_DOTDOT (plist->list[i].fname->str))
            list->list[i].fname = mc_g_string_dup (plist->list[i].fname);
        else
        {
            vfs_path_t *tmp_vpath;

            tmp_vpath =
                vfs_path_append_new (pdescr->root_vpath, plist->list[i].fname->str, (char *) NULL);
            list->list[i].fname = g_string_new_take (vfs_path_free (tmp_vpath, FALSE));
        }
        list->list[i].f.link_to_dir = plist->list[i].f.link_to_dir;
        list->list[i].f.stale_link = plist->list[i].f.stale_link;
        list->list[i].f.dir_size_computed = plist->list[i].f.dir_size_computed;
        list->list[i].f.marked = plist->list[i].f.marked;
        list->list[i].st = plist->list[i].st;
        list->list[i].name_sort_key = plist->list[i].name_sort_key;
        list->list[i].extension_sort_key = plist->list[i].extension_sort_key;
    }

    panel->is_panelized = TRUE;
    panel_panelize_absolutize_if_needed (panel);

    panel_set_current_by_name (panel, NULL);
}

/* --------------------------------------------------------------------------------------------- */

/**
 * Change root directory of panelized content.
 * @param panel file panel
 * @param new_root new path
 */
void
panel_panelize_change_root (WPanel *panel, const vfs_path_t *new_root)
{
    if (panel->panelized_descr == NULL)
        panel->panelized_descr = panelized_descr_new ();
    else
        vfs_path_free (panel->panelized_descr->root_vpath, TRUE);

    panel->panelized_descr->root_vpath = vfs_path_clone (new_root);
}

/* --------------------------------------------------------------------------------------------- */

/**
 * Conditionally switches a panel's directory to "/" (root).
 *
 * If a panelized panel's listing contain absolute paths, this function
 * sets the panel's directory to "/". Otherwise it does nothing.
 *
 * Rationale:
 *
 * This makes tokenized strings like "%d/%p" work. This also makes other
 * places work where such naive concatenation is done in code (e.g., when
 * pressing ctrl+shift+enter, for CK_PutCurrentFullSelected).
 *
 * When to call:
 *
 * You should always call this function after you populate the listing
 * of a panelized panel.
 */
void
panel_panelize_absolutize_if_needed (WPanel *panel)
{
    const dir_list *const list = &panel->dir;

    /* Note: We don't support mixing of absolute and relative paths, which is
     * why it's ok for us to check only the 1st entry. */
    if (list->len > 1 && g_path_is_absolute (list->list[1].fname->str))
    {
        vfs_path_t *root;

        root = vfs_path_from_str (PATH_SEP_STR);
        panel_set_cwd (panel, root);
        if (panel == current_panel)
            mc_chdir (root);
        vfs_path_free (root, TRUE);
    }
}

/* --------------------------------------------------------------------------------------------- */

/**
 * Saves the contents of the panel into a snapshot, so it may be restored later
 * by panel_panelize_restore().
 */
void
panel_panelize_save (WPanel *panel)
{
    int i;
    dir_list *list = &panel->dir;
    dir_list *plist;

    panel_panelize_change_root (panel, panel->cwd_vpath);

    plist = &panel->panelized_descr->list;

    if (plist->len > 0)
        dir_list_clean (plist);
    if (panel->dir.len == 0)
        return;

    if (panel->dir.len > plist->size)
        dir_list_grow (plist, panel->dir.len - plist->size);
    plist->len = panel->dir.len;

    for (i = 0; i < panel->dir.len; i++)
    {
        plist->list[i].fname = mc_g_string_dup (list->list[i].fname);
        plist->list[i].f.link_to_dir = list->list[i].f.link_to_dir;
        plist->list[i].f.stale_link = list->list[i].f.stale_link;
        plist->list[i].f.dir_size_computed = list->list[i].f.dir_size_computed;
        plist->list[i].f.marked = list->list[i].f.marked;
        plist->list[i].st = list->list[i].st;
        plist->list[i].name_sort_key = list->list[i].name_sort_key;
        plist->list[i].extension_sort_key = list->list[i].extension_sort_key;
    }
}

/* --------------------------------------------------------------------------------------------- */

void
panel_init (void)
{
    panel_sort_up_char = mc_skin_get ("widget-panel", "sort-up-char", "'");
    panel_sort_down_char = mc_skin_get ("widget-panel", "sort-down-char", ".");
    panel_hiddenfiles_show_char = mc_skin_get ("widget-panel", "hiddenfiles-show-char", ".");
    panel_hiddenfiles_hide_char = mc_skin_get ("widget-panel", "hiddenfiles-hide-char", ".");
    panel_history_prev_item_char = mc_skin_get ("widget-panel", "history-prev-item-char", "<");
    panel_history_next_item_char = mc_skin_get ("widget-panel", "history-next-item-char", ">");
    panel_history_show_list_char = mc_skin_get ("widget-panel", "history-show-list-char", "^");
    panel_filename_scroll_left_char =
        mc_skin_get ("widget-panel", "filename-scroll-left-char", "{");
    panel_filename_scroll_right_char =
        mc_skin_get ("widget-panel", "filename-scroll-right-char", "}");

    string_file_name_buffer = g_string_sized_new (MC_MAXFILENAMELEN);

    mc_event_add (MCEVENT_GROUP_FILEMANAGER, "update_panels", event_update_panels, NULL, NULL);
    mc_event_add (MCEVENT_GROUP_FILEMANAGER, "panel_save_current_file_to_clip_file",
                  panel_save_current_file_to_clip_file, NULL, NULL);
}

/* --------------------------------------------------------------------------------------------- */

void
panel_deinit (void)
{
    g_free (panel_sort_up_char);
    g_free (panel_sort_down_char);
    g_free (panel_hiddenfiles_show_char);
    g_free (panel_hiddenfiles_hide_char);
    g_free (panel_history_prev_item_char);
    g_free (panel_history_next_item_char);
    g_free (panel_history_show_list_char);
    g_free (panel_filename_scroll_left_char);
    g_free (panel_filename_scroll_right_char);
    g_string_free (string_file_name_buffer, TRUE);
}

/* --------------------------------------------------------------------------------------------- */

gboolean
panel_cd (WPanel *panel, const vfs_path_t *new_dir_vpath, enum cd_enum exact)
{
    gboolean res;
    const vfs_path_t *_new_dir_vpath = new_dir_vpath;

    if (panel->is_panelized)
    {
        size_t new_vpath_len;

        new_vpath_len = vfs_path_len (new_dir_vpath);
        if (vfs_path_equal_len (new_dir_vpath, panel->panelized_descr->root_vpath, new_vpath_len))
            _new_dir_vpath = panel->panelized_descr->root_vpath;
    }

    res = panel_do_cd (panel, _new_dir_vpath, exact);

    if (res)
    {
        const vfs_path_element_t *path_element;

        path_element = vfs_path_get_by_index (panel->cwd_vpath, -1);
        if (path_element->encoding != NULL)
            panel->codepage = get_codepage_index (path_element->encoding);
        else
            panel->codepage = SELECT_CHARSET_NO_TRANSLATE;
    }

    return res;
}

/* --------------------------------------------------------------------------------------------- */
