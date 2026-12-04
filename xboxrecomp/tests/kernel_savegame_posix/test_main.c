/*
 * Savegame file paths on a POSIX host.
 *
 * XDeleteSaveGame and XCreateSaveGame open a save directory, then open or
 * create its children relative to that handle (ObjectAttributes->RootDirectory),
 * and delete a directory by setting the delete disposition on its handle.
 * kernel_file.c's POSIX branch has to honour each of those. Calls go straight
 * to the xbox_Nt* functions, which is what the bridge does after it has
 * rebuilt the guest's OBJECT_ATTRIBUTES; tests/kernel_object_paths covers the
 * guest-memory side on Windows.
 */
#include "kernel.h"
#include "win32_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>

/* Provided by the generated title; a regression harness has no title. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-58s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static char save_root[1024];   /* host side of T:\ */

static int is_dir(const char *rel)
{
    char p[2048];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", save_root, rel);
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static int exists(const char *rel)
{
    char p[2048];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", save_root, rel);
    return stat(p, &st) == 0;
}

/* NtCreateFile with an Xbox path, optionally relative to a directory handle. */
static NTSTATUS open_path(HANDLE root, const char *name, ULONG disposition,
                          ULONG options, HANDLE *out, ULONG *info)
{
    char buf[256];
    XBOX_ANSI_STRING s;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    NTSTATUS st;

    snprintf(buf, sizeof buf, "%s", name);
    s.Length = (USHORT)strlen(buf);
    s.MaximumLength = (USHORT)sizeof buf;
    s.Buffer = buf;
    memset(&oa, 0, sizeof oa);
    oa.RootDirectory = root;
    oa.ObjectName = &s;
    memset(&ios, 0, sizeof ios);
    *out = NULL;
    st = xbox_NtCreateFile(out, XBOX_GENERIC_READ | XBOX_DELETE | XBOX_SYNCHRONIZE,
                           &oa, &ios, NULL, 0, 7, disposition, options);
    if (info) *info = (ULONG)ios.Information;
    return st;
}

static NTSTATUS set_delete(HANDLE h, NTSTATUS *ios_status)
{
    XBOX_FILE_DISPOSITION_INFORMATION d = { TRUE };
    XBOX_IO_STATUS_BLOCK ios;
    NTSTATUS st;
    memset(&ios, 0, sizeof ios);
    st = xbox_NtSetInformationFile(h, &ios, &d, sizeof d,
                                   XboxFileDispositionInformation);
    if (ios_status) *ios_status = ios.Status;
    return st;
}

int main(void)
{
    char base[] = "/tmp/kernel_savegame_posix_XXXXXX";
    char game[512], save[512], cmd[2048], detail[128];
    HANDLE root = NULL, h = NULL;
    ULONG info = 0;
    NTSTATUS st;
    FILE *f;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!mkdtemp(base)) { perror("mkdtemp"); return 2; }
    snprintf(game, sizeof game, "%s/game", base);
    snprintf(save, sizeof save, "%s/save", base);
    mkdir(game, 0755);
    xbox_path_init(game, save);               /* T:\ is <save>/TitleData */
    snprintf(save_root, sizeof save_root, "%s/TitleData", save);

    /* A directory create is a create, and a second one is a collision. */
    st = open_path(NULL, "T:\\Slot", XBOX_FILE_CREATE,
                   XBOX_FILE_DIRECTORY_FILE, &root, &info);
    snprintf(detail, sizeof detail, "status 0x%08X info %u", st, info);
    check(st == STATUS_SUCCESS && info == 2 && is_dir("Slot"),
          "directory create succeeds (FILE_CREATED)", detail);

    st = open_path(NULL, "T:\\Slot", XBOX_FILE_CREATE,
                   XBOX_FILE_DIRECTORY_FILE, &h, NULL);
    snprintf(detail, sizeof detail, "status 0x%08X, expected 0xC0000035", st);
    check(st == STATUS_OBJECT_NAME_COLLISION,
          "directory create on an existing directory collides", detail);
    if (NT_SUCCESS(st)) xbox_NtClose(h);

    st = open_path(NULL, "T:\\Slot", XBOX_FILE_OPEN_IF,
                   XBOX_FILE_DIRECTORY_FILE, &h, &info);
    snprintf(detail, sizeof detail, "status 0x%08X info %u", st, info);
    check(st == STATUS_SUCCESS && info == 1,
          "directory open-if on an existing directory opens it", detail);
    if (NT_SUCCESS(st)) xbox_NtClose(h);

    /* Children relative to the directory handle. */
    snprintf(cmd, sizeof cmd, "%s/Slot/save.dat", save_root);
    f = fopen(cmd, "wb");
    if (f) { fputs("roundtrip", f); fclose(f); }

    st = open_path(root, "save.dat", XBOX_FILE_OPEN,
                   XBOX_FILE_NON_DIRECTORY_FILE, &h, NULL);
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == STATUS_SUCCESS, "relative open finds the child file", detail);
    if (NT_SUCCESS(st)) {
        char data[16] = { 0 };
        XBOX_IO_STATUS_BLOCK ios;
        st = xbox_NtReadFile(h, NULL, NULL, NULL, &ios, data, 9, NULL);
        check(NT_SUCCESS(st) && !memcmp(data, "roundtrip", 9),
              "relative open reads the child's contents", NULL);
        xbox_NtClose(h);
    }

    st = open_path(root, "Sub", XBOX_FILE_CREATE, XBOX_FILE_DIRECTORY_FILE,
                   &h, NULL);
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(st == STATUS_SUCCESS && is_dir("Slot/Sub"),
          "relative directory create lands inside the root", detail);
    if (NT_SUCCESS(st)) xbox_NtClose(h);

    st = open_path(root, "Sub\\missing", XBOX_FILE_OPEN,
                   XBOX_FILE_NON_DIRECTORY_FILE, &h, NULL);
    snprintf(detail, sizeof detail, "status 0x%08X, expected a not-found", st);
    check(st == STATUS_OBJECT_NAME_NOT_FOUND,
          "relative open of a missing child reports not found", detail);
    if (NT_SUCCESS(st)) xbox_NtClose(h);

    /* Delete disposition on an empty directory removes it. */
    snprintf(cmd, sizeof cmd, "%s/Slot/Gone", save_root);
    mkdir(cmd, 0755);                 /* made on the host, not by the code under test */
    st = open_path(root, "Gone", XBOX_FILE_OPEN, XBOX_FILE_DIRECTORY_FILE,
                   &h, NULL);
    snprintf(detail, sizeof detail, "status 0x%08X", st);
    check(NT_SUCCESS(st), "relative open of an empty directory", detail);
    if (NT_SUCCESS(st)) {
        st = set_delete(h, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == STATUS_SUCCESS && !exists("Slot/Gone"),
              "delete disposition removes an empty directory", detail);
        xbox_NtClose(h);
    }

    /* A directory that still holds a file is not deleted, and says so. */
    snprintf(cmd, sizeof cmd, "%s/Slot/Full", save_root);
    mkdir(cmd, 0755);
    snprintf(cmd, sizeof cmd, "%s/Slot/Full/kept.dat", save_root);
    f = fopen(cmd, "wb");
    if (f) { fputs("x", f); fclose(f); }
    st = open_path(root, "Full", XBOX_FILE_OPEN, XBOX_FILE_DIRECTORY_FILE,
                   &h, NULL);
    check(NT_SUCCESS(st), "relative open of a non-empty directory", NULL);
    if (NT_SUCCESS(st)) {
        NTSTATUS ios_status = 0;
        st = set_delete(h, &ios_status);
        snprintf(detail, sizeof detail, "status 0x%08X, iosb 0x%08X, expected 0xC0000101",
                 st, ios_status);
        check(st == STATUS_DIRECTORY_NOT_EMPTY &&
              ios_status == STATUS_DIRECTORY_NOT_EMPTY,
              "delete disposition on a non-empty directory reports it", detail);
        check(is_dir("Slot/Full") && exists("Slot/Full/kept.dat"),
              "the non-empty directory and its file are left alone", NULL);
        xbox_NtClose(h);
    }

    xbox_NtClose(root);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", base);
    if (system(cmd) != 0) fprintf(stderr, "cleanup of %s failed\n", base);

    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
