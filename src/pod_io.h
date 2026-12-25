/* Checked file I/O. No delete-before-replace; Windows paths are UTF-8 from Modtopia. */
#ifndef POD_IO_H
#define POD_IO_H
#include <stddef.h>
#include <stdint.h>
#define PATH_CAP 2048
enum { IO_BAD=-1, IO_MISSING=0, IO_OK=1 };
static int path_append(char *out, size_t cap, const char *a, const char *b) {
    size_t i=0;
    if (!a || !b) return 0;
    for (; *a; a++) { if (i+1>=cap) return 0; out[i++]=*a; }
    for (; *b; b++) { if (i+1>=cap) return 0; out[i++]=*b; }
    out[i]=0; return 1;
}
#if defined(POD_WIN_PE) || defined(_WIN32)
typedef void *PHandle;
typedef uint16_t PWChar;
#ifdef POD_WIN_PE
#define PIMPORT extern
#else
#define PIMPORT __declspec(dllimport)
#endif
PIMPORT int MultiByteToWideChar(unsigned, unsigned, const char *, int, PWChar *, int);
PIMPORT PHandle CreateFileW(const PWChar *, unsigned, unsigned, void *, unsigned, unsigned, PHandle);
PIMPORT int ReadFile(PHandle, void *, unsigned, unsigned *, void *);
PIMPORT int WriteFile(PHandle, const void *, unsigned, unsigned *, void *);
PIMPORT int FlushFileBuffers(PHandle);
PIMPORT int CloseHandle(PHandle);
PIMPORT int MoveFileExW(const PWChar *, const PWChar *, unsigned);
PIMPORT unsigned GetLastError(void);
PIMPORT int DeleteFileW(const PWChar *);
#define INVALID_HANDLE ((PHandle)(intptr_t)-1)
static int to_wide(const char *path,PWChar *w) {
    return MultiByteToWideChar(65001,8,path,-1,w,PATH_CAP)>0;
}
/* These buffers are used only by the serialized event callbacks. */
static PWChar wpath[PATH_CAP], wtmp[PATH_CAP];
static int file_read(const char *path, uint8_t *buf, size_t n) {
    if (!to_wide(path,wpath)) return IO_BAD;
    PHandle h=CreateFileW(wpath,0x80000000u,1,NULL,3,0x80,NULL);
    if(h==INVALID_HANDLE) return GetLastError()==2 ? IO_MISSING : IO_BAD;
    unsigned got=0, tail=0; uint8_t extra=0;
    int ok=ReadFile(h,buf,(unsigned)n,&got,NULL) && got==n &&
           ReadFile(h,&extra,1,&tail,NULL) && tail==0;
    if(!CloseHandle(h)) ok=0;
    return ok? IO_OK:IO_BAD;
}
static int file_replace(const char *path,const uint8_t *buf,size_t n) {
    char tmp[PATH_CAP];
    if(!path_append(tmp,sizeof(tmp),path,".tmp")||!to_wide(path,wpath)||!to_wide(tmp,wtmp)) return 0;
    PHandle h=CreateFileW(wtmp,0x40000000u,0,NULL,2,0x80,NULL);
    if(h==INVALID_HANDLE) return 0;
    unsigned got=0;
    int ok=WriteFile(h,buf,(unsigned)n,&got,NULL)&&got==n&&FlushFileBuffers(h);
    if(!CloseHandle(h)) ok=0;
    if(ok && MoveFileExW(wtmp,wpath,1|8)) return 1;
    DeleteFileW(wtmp);
    return 0;
}
#else
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
static int file_read(const char *path,uint8_t *buf,size_t n) {
    FILE *f=fopen(path,"rb");
    if(!f) return errno==ENOENT?IO_MISSING:IO_BAD;
    int ok=fread(buf,1,n,f)==n && fgetc(f)==EOF && !ferror(f);
    if(fclose(f)!=0) ok=0;
    return ok?IO_OK:IO_BAD;
}
static int file_replace(const char *path,const uint8_t *buf,size_t n) {
    char tmp[PATH_CAP];
    if(!path_append(tmp,sizeof(tmp),path,".tmp")) return 0;
    FILE *f=fopen(tmp,"wb");
    if(!f) return 0;
    int ok=fwrite(buf,1,n,f)==n && fflush(f)==0 && fsync(fileno(f))==0;
    if(fclose(f)!=0) ok=0;
    if(ok && rename(tmp,path)==0) return 1;
    unlink(tmp); return 0;
}
#endif
#endif
