/* libcompat (docs/libs/LIBCOMPAT.md): <dirent.h>, directories on the volume
 * (esp.volume's list). opendir reads the whole directory at once: a
 * snapshot, what changes afterwards is not seen. `.` and `..` are not
 * listed. Names are as the volume gives them (the long name, else the 8.3
 * one). d_ino is a hash of the path, as stat's st_ino; d_type is DT_REG or
 * DT_DIR. */
#ifndef _DIRENT_H
#define _DIRENT_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

#define DT_UNKNOWN 0
#define DT_DIR     4
#define DT_REG     8

struct dirent {
    ino_t d_ino;
    off_t d_off;                       /* the index of the next entry */
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[256];
};

typedef struct __libc_dir DIR;

/* NULL with errno: ENOENT, ENOTDIR, ENAMETOOLONG, ENOMEM, the volume's. */
DIR *opendir(const char *path);
/* The next entry (valid until the next call on dir), or NULL at the end. */
struct dirent *readdir(DIR *dir);
int closedir(DIR *dir);
/* From the first entry again (the same snapshot). */
void rewinddir(DIR *dir);

#ifdef __cplusplus
}
#endif

#endif
