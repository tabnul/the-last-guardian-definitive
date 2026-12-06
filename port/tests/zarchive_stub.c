/* Stand-in for the .zar reader (gpu/shim/zarchive_bridge.cpp, in the GPU library) for tests
 * that build runtime_file.c without that library: every archive fails to open. */
#include "runtime_zarchive.h"

ZArchive *zarchive_open(const char *path) { (void)path; return NULL; }
void zarchive_close(ZArchive *archive) { (void)archive; }
uint64_t zarchive_size(const ZArchive *archive) { (void)archive; return 0; }
const char *zarchive_error(void) { return "no .zar reader in this test"; }
int64_t zarchive_find(ZArchive *archive, const char *path) { (void)archive; (void)path; return ZARCHIVE_NONE; }
int zarchive_is_file(ZArchive *archive, int64_t node) { (void)archive; (void)node; return 0; }
uint64_t zarchive_entry_size(ZArchive *archive, int64_t node) { (void)archive; (void)node; return 0; }
int zarchive_child(ZArchive *archive, int64_t node, uint32_t index, char *name, size_t size, int *is_file) {
    (void)archive; (void)node; (void)index; (void)name; (void)size; (void)is_file;
    return 0;
}
uint64_t zarchive_read(ZArchive *archive, int64_t node, uint64_t offset, void *buffer, uint64_t length) {
    (void)archive; (void)node; (void)offset; (void)buffer; (void)length;
    return 0;
}
void zarchive_take_stats(ZArchiveStats *out) { *out = (ZArchiveStats){0}; }
int zarchive_pack(const char *folder, const char *out_path) { (void)folder; (void)out_path; return 1; }
