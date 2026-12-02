/* wl-clipboard
 *
 * Copyright © 2018-2026 Sergey Bugaev <bugaevc@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef UTIL_FILES_H
#define UTIL_FILES_H

struct wl_display;
void complain_about_closed_stdio(struct wl_display *wl_display);

int create_anonymous_file(void);

void trim_trailing_newline(const char *file_path);

/* These functions return owned strings, so make sure
 * to free() their return values when done with them.
 */

char *path_for_fd(int fd);
char *infer_mime_type_from_contents(const char *file_path);
char *infer_mime_type_from_name(const char *file_path);

/* A list of MIME classes, such as the superclasses of a MIME type.
 * A NULL pointer represents an empty list.
 */
struct mime_class_list {
    char *mime_type;
    struct mime_class_list *next;
};

/* Returns the superclasses of the given MIME type, as defined by the
 * shared MIME-info database, ordered from most to least specific.
 * Returns NULL if the type has no known superclasses or the database
 * is unavailable.
 */
struct mime_class_list *mime_type_get_superclasses(const char *mime_type);
void mime_class_list_free(struct mime_class_list *list);

/* Returns the name of a new file */
char *dump_stdin_into_a_temp_file(void);

#endif /* UTIL_FILES_H */
