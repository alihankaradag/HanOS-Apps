#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include "m_misc.h"
#include "w_file.h"
#include "z_zone.h"

typedef struct
{
    wad_file_t wad;
    FILE *fstream;
    int fd;
} stdc_wad_file_t;

extern wad_file_class_t stdc_wad_file;

static wad_file_t *W_StdC_OpenFile(char *path)
{
    stdc_wad_file_t *result;
    FILE *fstream = fopen(path, "rb");
    if (fstream == NULL) return NULL;
    setvbuf(fstream, NULL, _IONBF, 0);

    result = Z_Malloc(sizeof(stdc_wad_file_t), PU_STATIC, 0);
    result->wad.file_class = &stdc_wad_file;
    result->wad.mapped = NULL;
    result->wad.length = M_FileLength(fstream);
    result->fstream = fstream;
    result->fd = fileno(fstream);
    return &result->wad;
}

static void W_StdC_CloseFile(wad_file_t *wad)
{
    stdc_wad_file_t *stdc_wad = (stdc_wad_file_t *)wad;
    if (stdc_wad->fd >= 0) {
        (void)posix_fadvise(stdc_wad->fd, 0, 0, POSIX_FADV_DONTNEED);
    }
    fclose(stdc_wad->fstream);
    Z_Free(stdc_wad);
}

size_t W_StdC_Read(wad_file_t *wad, unsigned int offset,
                   void *buffer, size_t buffer_len)
{
    stdc_wad_file_t *stdc_wad = (stdc_wad_file_t *)wad;
    size_t result = (size_t)pread(stdc_wad->fd, buffer, buffer_len, (off_t)offset);
    /* Immediately drop WAD pages from Linux page cache so DOOM's Zone heap never swaps to SD! */
    (void)posix_fadvise(stdc_wad->fd, (off_t)(offset & ~4095U), (off_t)(buffer_len + 8192U), POSIX_FADV_DONTNEED);
    return result;
}

wad_file_class_t stdc_wad_file =
{
    W_StdC_OpenFile,
    W_StdC_CloseFile,
    W_StdC_Read,
};
