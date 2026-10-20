/* M4.3 own test (TARGETS.md #2, DECISIONS #58): libmc against the memory card server, end to end.
 * Built by tests/elf/samples.mk against the image's ps2sdk, linked with libmc, twice: mctest
 * (rom0:XSIO2MAN + XMCMAN + XMCSERV, the XMCSERV protocol) and mctestold (the same source with
 * -DMC_OLD_PROTOCOL: rom0:SIO2MAN + MCMAN + MCSERV, the old protocol libmc falls back to).
 *
 * Every libmc call is asynchronous; the program waits for each with mcSync(MC_WAIT) and prints
 * its result. It
 *   1. initializes libmc and probes both ports twice (mcGetInfo: type, free clusters, format;
 *      the first probe of a card answers -1, port 1 is empty);
 *   2. reads back a save a previous run left (byte-exact against the pattern) or reports none;
 *   3. unformats and formats card 0 (both answer 0; free space before and after);
 *   4. creates /RECOMP-MCTEST with save.dat (5000 bytes of a known pattern, written in two
 *      chunks, the second from an unaligned address), icon.sys (an mcIcon, 964 bytes) and
 *      delete.me (100 bytes from an unaligned address), and lists the directory and the root;
 *   5. changes into the directory and reads save.dat back: whole, after mcSeek from the start
 *      into an unaligned buffer, and past the end; reads icon.sys back;
 *   6. deletes delete.me (then -4 for the second try, -6 for the non-empty directory), changes
 *      icon.sys's attributes (write-protected: opening it for writing is -5) and save.dat's
 *      modification time with mcSetFileInfo, lists again;
 *   7. checks the answers libmc callers rely on: -4 for a missing path, -5 for a bad fd, -7 for
 *      a fourth open file, mcSync without a pending call, mcSync(MC_NOWAIT) polling;
 *   8. goes through the mc0: device of fileio (fioOpen/fioRead, fioGetstat, fioDopen/fioDread,
 *      fioMkdir/fioRmdir);
 *   9. prints the free space at the end and exits 0. The card keeps /RECOMP-MCTEST/save.dat and
 *      icon.sys, so a second run on the same card folder reads them in step 2.
 *
 * bin/samples/mctest.expected (and mctest_run2.expected, the second run on the same card)
 * is DERIVED FROM THIS SOURCE, libmc and the ps2sdk mcman/mcserv sources (DECISIONS #58), NOT
 * CAPTURED ON HARDWARE. */
#define NEWLIB_PORT_AWARE
#include <kernel.h>
#include <loadfile.h>
#include <sifrpc.h>
#include <fileio.h>
#include <stdio.h>
#include <string.h>

#include <libmc.h>

#ifdef MC_OLD_PROTOCOL
#define PROTOCOL "MCSERV"
#define MOD_SIO2MAN "rom0:SIO2MAN"
#define MOD_MCMAN "rom0:MCMAN"
#define MOD_MCSERV "rom0:MCSERV"
#else
#define PROTOCOL "XMCSERV"
#define MOD_SIO2MAN "rom0:XSIO2MAN"
#define MOD_MCMAN "rom0:XMCMAN"
#define MOD_MCSERV "rom0:XMCSERV"
#endif

#define DIR "/RECOMP-MCTEST"
#define SAVE_SIZE 5000

static u8 g_save[SAVE_SIZE + 64] __attribute__((aligned(64)));
static u8 g_back[SAVE_SIZE + 64] __attribute__((aligned(64)));
static mcIcon g_icon __attribute__((aligned(64)));
static mcIcon g_icon_back __attribute__((aligned(64)));
static sceMcTblGetDir g_table[16] __attribute__((aligned(64)));
static char g_curdir[1024];

static int wait_result(void)
{
    int cmd = -1, result = -1;
    mcSync(MC_WAIT, &cmd, &result);
    return result;
}

static void get_info(int port)
{
    int type = -1, free = -1, format = -1, r;
    mcGetInfo(port, 0, &type, &free, &format);
    r = wait_result();
    printf("mcGetInfo(%d): %d, type %d, free %d, format %d\n", port, r, type, free, format);
}

static int check(const u8 *got, const u8 *want, int n)
{
    return memcmp(got, want, n) == 0;
}

static void list(const char *pattern)
{
    int i, n;
    n = mcGetDir(0, 0, pattern, 0, 16, g_table);
    if (n == 0)
        n = wait_result();
    printf("mcGetDir(\"%s\"): %d\n", pattern, n);
    for (i = 0; i < n; i++) {
        const sceMcTblGetDir *e = &g_table[i];
        printf("  %-14s %5u attr %04x created %04u-%02u-%02u %02u:%02u:%02u modified %04u-%02u-%02u %02u:%02u:%02u\n",
               (const char *)e->EntryName, (unsigned)e->FileSizeByte, (unsigned)e->AttrFile, e->_Create.Year,
               e->_Create.Month, e->_Create.Day, e->_Create.Hour, e->_Create.Min, e->_Create.Sec, e->_Modify.Year,
               e->_Modify.Month, e->_Modify.Day, e->_Modify.Hour, e->_Modify.Min, e->_Modify.Sec);
    }
}

static int mc_open(const char *name, int mode)
{
    mcOpen(0, 0, name, mode);
    return wait_result();
}

static int mc_close(int fd)
{
    mcClose(fd);
    return wait_result();
}

static int mc_write(int fd, const void *p, int n)
{
    mcWrite(fd, p, n);
    return wait_result();
}

static int mc_read(int fd, void *p, int n)
{
    mcRead(fd, p, n);
    return wait_result();
}

static int mc_seek(int fd, int offset, int origin)
{
    mcSeek(fd, offset, origin);
    return wait_result();
}

static int mc_delete(const char *name)
{
    mcDelete(0, 0, name);
    return wait_result();
}

static void previous_save(void)
{
    int fd, n;
    fd = mc_open(DIR "/save.dat", sceMcFileAttrReadable);
    if (fd < 0) {
        printf("previous save: none (%d)\n", fd);
        return;
    }
    memset(g_back, 0, sizeof(g_back));
    n = mc_read(fd, g_back, SAVE_SIZE + 64);
    printf("previous save: %d bytes, %s\n", n, n == SAVE_SIZE && check(g_back, g_save, SAVE_SIZE) ? "OK" : "FAIL");
    printf("close: %d\n", mc_close(fd));
}

static void write_save(void)
{
    int fd;
    printf("mcMkDir: ");
    mcMkDir(0, 0, DIR);
    printf("%d\n", wait_result());

    fd = mc_open(DIR "/save.dat", sceMcFileCreateFile | sceMcFileAttrWriteable);
    printf("open save.dat: %d\n", fd);
    printf("write 3000: %d\n", mc_write(fd, g_save, 3000));
    printf("write 2000 (unaligned source): %d\n", mc_write(fd, g_save + 3000, 2000));
    printf("close: %d\n", mc_close(fd));

    memset(&g_icon, 0, sizeof(g_icon));
    memcpy(g_icon.head, "PS2D", 4);
    g_icon.type = MCICON_TYPE_SAVED_DATA;
    g_icon.nlOffset = 16;
    g_icon.trans = 0x60;
    memcpy(g_icon.title, "R\0e\0c\0o\0m\0p\0 \0m\0c\0t\0e\0s\0t\0", 26);
    strcpy((char *)g_icon.view, "mctest.icn");
    strcpy((char *)g_icon.copy, "mctest.icn");
    strcpy((char *)g_icon.del, "mctest.icn");
    fd = mc_open(DIR "/icon.sys", sceMcFileCreateFile | sceMcFileAttrWriteable);
    printf("open icon.sys: %d\n", fd);
    printf("write icon.sys: %d (sizeof mcIcon %d)\n", mc_write(fd, &g_icon, sizeof(g_icon)), (int)sizeof(g_icon));
    printf("close: %d\n", mc_close(fd));

    fd = mc_open(DIR "/delete.me", sceMcFileCreateFile | sceMcFileAttrWriteable);
    printf("open delete.me: %d\n", fd);
    printf("write 100 (unaligned source): %d\n", mc_write(fd, g_save + 1, 100));
    printf("close: %d\n", mc_close(fd));
}

static void read_back(void)
{
    int fd, n, r;
    memset(g_curdir, 0, sizeof(g_curdir));
    mcChdir(0, 0, DIR, g_curdir);
    r = wait_result();
    printf("mcChdir: %d, current dir \"%s\"\n", r, g_curdir);

    fd = mc_open("save.dat", sceMcFileAttrReadable);
    printf("open save.dat (relative): %d\n", fd);
    memset(g_back, 0, sizeof(g_back));
    n = mc_read(fd, g_back, SAVE_SIZE);
    printf("read all: %d, %s\n", n, n == SAVE_SIZE && check(g_back, g_save, SAVE_SIZE) ? "OK" : "FAIL");
    printf("seek 1234 from start: %d\n", mc_seek(fd, 1234, SEEK_SET));
    memset(g_back, 0, sizeof(g_back));
    n = mc_read(fd, g_back + 3, 100);
    printf("read 100 into an unaligned buffer: %d, %s\n", n, n == 100 && check(g_back + 3, g_save + 1234, 100) ? "OK" : "FAIL");
    printf("seek -10 from end: %d\n", mc_seek(fd, -10, SEEK_END));
    n = mc_read(fd, g_back, 100);
    printf("read past the end: %d, %s\n", n, n == 10 && check(g_back, g_save + SAVE_SIZE - 10, 10) ? "OK" : "FAIL");
    printf("read at the end: %d\n", mc_read(fd, g_back, 100));
    printf("close: %d\n", mc_close(fd));

    fd = mc_open("icon.sys", sceMcFileAttrReadable);
    memset(&g_icon_back, 0, sizeof(g_icon_back));
    n = mc_read(fd, &g_icon_back, 2000);
    printf("read icon.sys: %d, %s\n", n, n == (int)sizeof(g_icon) && check((const u8 *)&g_icon_back, (const u8 *)&g_icon, sizeof(g_icon)) ? "OK" : "FAIL");
    printf("close: %d\n", mc_close(fd));
}

static void change(void)
{
    static sceMcTblGetDir info __attribute__((aligned(64)));
    int r;
    printf("delete delete.me: %d\n", mc_delete("delete.me"));
    printf("delete delete.me again: %d\n", mc_delete("delete.me"));
    printf("delete the directory: %d\n", mc_delete(DIR));

    memset(&info, 0, sizeof(info));
    info.AttrFile = sceMcFileAttrReadable | sceMcFileAttrExecutable;
    mcSetFileInfo(0, 0, "icon.sys", &info, sceMcFileInfoAttr);
    printf("protect icon.sys: %d\n", wait_result());
    printf("open icon.sys for writing: %d\n", mc_open("icon.sys", sceMcFileAttrWriteable));
    list("icon.sys");
    info.AttrFile = sceMcFileAttrReadable | sceMcFileAttrWriteable | sceMcFileAttrExecutable | sceMcFileAttrClosed | sceMcFile0400;
    mcSetFileInfo(0, 0, "icon.sys", &info, sceMcFileInfoAttr);
    printf("unprotect icon.sys: %d\n", wait_result());

    info._Modify.Year = 2026;
    info._Modify.Month = 10;
    info._Modify.Day = 19;
    info._Modify.Hour = 12;
    info._Modify.Min = 34;
    info._Modify.Sec = 56;
    mcSetFileInfo(0, 0, "save.dat", &info, sceMcFileInfoModify);
    r = wait_result();
    printf("set save.dat modified: %d\n", r);
    list("*");
}

static void errors(void)
{
    int fd[4], i, r, cmd = -1, result = -1, type, free, format;
    printf("open a missing path: %d\n", mc_open("/nope/x", sceMcFileAttrReadable));
    printf("close a bad fd: %d\n", mc_close(5));
    for (i = 0; i < 4; i++)
        fd[i] = mc_open("save.dat", sceMcFileAttrReadable);
    printf("four opens: %d %d %d %d\n", fd[0], fd[1], fd[2], fd[3]);
    for (i = 0; i < 3; i++)
        mc_close(fd[i]);
    printf("mcSync with nothing pending: %d\n", mcSync(MC_NOWAIT, &cmd, &result));
    mcGetInfo(0, 0, &type, &free, &format);
    while ((r = mcSync(MC_NOWAIT, &cmd, &result)) == 0)
        ;
    printf("mcSync(MC_NOWAIT) after mcGetInfo: %d, cmd %d, result %d\n", r, cmd, result);
#ifndef MC_OLD_PROTOCOL
    mcGetEntSpace(0, 0, DIR);
    printf("mcGetEntSpace: %d\n", wait_result());
#else
    printf("mcGetEntSpace (XMCSERV only): %d\n", mcGetEntSpace(0, 0, DIR));
#endif
}

static void through_fileio(void)
{
    static u8 buf[64] __attribute__((aligned(64)));
    io_stat_t st;
    io_dirent_t de;
    int fd, n;
    fd = fioOpen("mc0:" DIR "/save.dat", FIO_O_RDONLY);
    n = fd >= 0 ? fioRead(fd, buf, 16) : fd;
    printf("fioOpen/fioRead mc0:save.dat: %s, %d bytes, %s\n", fd >= 0 ? "open" : "failed", n,
           n == 16 && check(buf, g_save, 16) ? "OK" : "FAIL");
    if (fd >= 0)
        fioClose(fd);
    memset(&st, 0, sizeof(st));
    n = fioGetstat("mc0:" DIR "/save.dat", &st);
    printf("fioGetstat: %d, mode %04x, size %u\n", n, st.mode, st.size);
    printf("fioMkdir mc0:sub: %d\n", fioMkdir("mc0:" DIR "/sub"));
    fd = fioDopen("mc0:" DIR);
    printf("fioDopen: %s\n", fd >= 0 ? "open" : "failed");
    if (fd >= 0) {
        while (fioDread(fd, &de) > 0)
            printf("  %-10s mode %04x size %u\n", de.name, de.stat.mode, de.stat.size);
        fioDclose(fd);
    }
    printf("fioRmdir mc0:sub: %d\n", fioRmdir("mc0:" DIR "/sub"));
    printf("fioOpen mc1: (no card): %d\n", fioOpen("mc1:x", FIO_O_RDONLY));
}

int main(void)
{
    int i, r;
    for (i = 0; i < SAVE_SIZE + 64; i++)
        g_save[i] = (u8)((i * 7 + 3) ^ (i >> 8));

    SifInitRpc(0);
    printf("mctest: %s protocol\n", PROTOCOL);
    if (SifLoadModule(MOD_SIO2MAN, 0, NULL) < 0 || SifLoadModule(MOD_MCMAN, 0, NULL) < 0 ||
        SifLoadModule(MOD_MCSERV, 0, NULL) < 0) {
        printf("module load failed\n");
        return 1;
    }
    r = mcInit(MC_TYPE_XMC);
    printf("mcInit: %d\n", r);
    if (r < 0)
        return 1;
    for (i = 0; i < 2; i++) {
        get_info(i);
        get_info(i);
    }

    previous_save();

    mcUnformat(0, 0);
    printf("mcUnformat: %d\n", wait_result());
    get_info(0);
    mcFormat(0, 0);
    printf("mcFormat: %d\n", wait_result());
    get_info(0);

    write_save();
    get_info(0);
    list(DIR "/*");
    list("/*");
    read_back();
    change();
    errors();
    through_fileio();

    memset(g_curdir, 0, sizeof(g_curdir));
    mcChdir(0, 0, "/", g_curdir);
    r = wait_result();
    printf("mcChdir /: %d, current dir \"%s\"\n", r, g_curdir);
    get_info(0);
    printf("mctest done\n");
    return 0;
}
