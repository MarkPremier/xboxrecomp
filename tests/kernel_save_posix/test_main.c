#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef void (*guest_fn)(void);
extern guest_fn recomp_lookup_kernel(uint32_t);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;
guest_fn recomp_lookup(uint32_t va) { (void)va; return NULL; }
guest_fn recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

static int failures;
static void check(int ok, const char *description)
{
    printf("%s: %s\n", ok ? "PASS" : "FAIL", description);
    failures += !ok;
}

static XBOX_OBJECT_ATTRIBUTES attributes(HANDLE directory, XBOX_ANSI_STRING *name, const char *path)
{
    name->Length = (USHORT)strlen(path);
    name->MaximumLength = name->Length + 1;
    name->Buffer = (char *)path;
    return (XBOX_OBJECT_ATTRIBUTES){.RootDirectory = directory, .ObjectName = name};
}

static NTSTATUS open_file(HANDLE directory, const char *path, ULONG disposition, ULONG options, HANDLE *file)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa = attributes(directory, &name, path);
    XBOX_IO_STATUS_BLOCK ios = {0};
    *file = NULL;
    return xbox_NtCreateFile(file, XBOX_GENERIC_READ | XBOX_GENERIC_WRITE, &oa, &ios,
                             NULL, 0, 0, disposition, options);
}

/* Open a directory through the guest bridge, read one entry, then close.
 * XAPI can stop a search at its first match, without reading to the end. */
static int guest_scan(uint8_t *ram, const char *path, const char *expected)
{
    uint32_t *sp = (void *)(ram + 0x20000);
    uint32_t *oa = (void *)(ram + 0x21000);
    uint16_t *name = (void *)(ram + 0x22000);
    uint32_t *token = (void *)(ram + 0x24000);
    oa[0] = 0;
    oa[1] = 0x22000;
    name[0] = strlen(path);
    name[1] = name[0] + 1;
    *(uint32_t *)(ram + 0x22004) = 0x23000;
    strcpy((char *)ram + 0x23000, path);
    uint32_t open_args[] = {0xBEEF0001, 0x24000, 1, 0x21000, 0x25000, 7, XBOX_FILE_DIRECTORY_FILE};
    memcpy(sp, open_args, sizeof open_args);
    g_esp = 0x20000;
    recomp_lookup_kernel(*(uint32_t *)(ram + 0x10000))();
    if (g_eax) return 0;
    uint32_t query_args[] = {0xBEEF0001, *token, 0, 0, 0, 0x25000, 0x26000, 512, 1, 0, 0};
    memcpy(sp, query_args, sizeof query_args);
    g_esp = 0x20000;
    recomp_lookup_kernel(*(uint32_t *)(ram + 0x10004))();
    const XBOX_FILE_DIRECTORY_INFORMATION *entry = (const void *)(ram + 0x26000);
    int ok = !g_eax && entry->FileNameLength == strlen(expected) &&
             !memcmp(entry->FileName, expected, entry->FileNameLength);
    sp[0] = 0xBEEF0001;
    sp[1] = *token;
    g_esp = 0x20000;
    recomp_lookup_kernel(*(uint32_t *)(ram + 0x10008))();
    return ok && !g_eax;
}

int main(void)
{
    char root[] = "/tmp/xbox-save-test.XXXXXX";
    if (!mkdtemp(root)) return 2;
    xbox_path_init(root, root);
    HANDLE first, second, file;
    if (open_file(NULL, "D:\\first", XBOX_FILE_OPEN_IF, XBOX_FILE_DIRECTORY_FILE, &first) ||
        open_file(NULL, "D:\\second", XBOX_FILE_OPEN_IF, XBOX_FILE_DIRECTORY_FILE, &second)) return 2;
    char path[128];
    snprintf(path, sizeof path, "%s/first/gamedata", root);
    FILE *fixture = fopen(path, "wb");
    if (!fixture) return 2;
    fputs("old save", fixture);
    if (fclose(fixture)) return 2;

    NTSTATUS status = open_file(first, "GameData", XBOX_FILE_OVERWRITE, 0, &file);
    check(!status && file, "overwrite mixed-case GameData relative to its save directory");
    if (file) xbox_NtClose(file);
    struct stat info;
    check(!stat(path, &info) && info.st_size == 0, "overwrite targets the existing save");
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa = attributes(first, &name, "GAMEDATA");
    XBOX_FILE_NETWORK_OPEN_INFORMATION metadata;
    check(!xbox_NtQueryFullAttributesFile(&oa, &metadata), "query a save relative to its directory");
    check(!xbox_NtDeleteFile(&oa) && access(path, F_OK) != 0, "delete a save relative to its directory");

    const char *names[] = {"first/first-save", "second/second-save"};
    for (unsigned i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%s/%s", root, names[i]);
        fixture = fopen(path, "wb");
        if (!fixture || fclose(fixture)) return 2;
    }
    xbox_NtClose(first);
    xbox_NtClose(second);
    uint8_t *ram = VirtualAlloc(NULL, 16 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!ram) return 2;
    g_xbox_mem_offset = (ptrdiff_t)ram;
    *(uint32_t *)(ram + 0x10000) = 0x800000CA; /* NtOpenFile */
    *(uint32_t *)(ram + 0x10004) = 0x800000CF; /* NtQueryDirectoryFile */
    *(uint32_t *)(ram + 0x10008) = 0x800000BB; /* NtClose */
    xbox_kernel_set_thunk_address(0x10000, 3);
    xbox_kernel_bridge_init();
    int scans = 1;
    for (int i = 0; i < 80; i++) {
        if (!guest_scan(ram, i % 2 ? "D:\\first" : "D:\\second", i % 2 ? "first-save" : "second-save")) {
            scans = 0;
            break;
        }
    }
    check(scans, "80 partial save-directory scans start fresh after guest close");
    VirtualFree(ram, 0, MEM_RELEASE);
    return failures != 0;
}
