// What does libsmbclient show for a server-side symlink?  A research tool for tools/nettest/README.md
// ("Symlinks over SMB"): for every entry of an smb:// folder it prints what the player could see.
//   link_probe <smb://host[:port]/share/folder> [user pass]     (guest when no user)
// Per entry: smbc_readdir type, readdirplus2 attrs / stat, smbc_stat (mode, ino, nlink, dev, size),
// the DOS-attribute xattrs. Not part of the player or of run.sh.
#include <libsmbclient.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>

static const char* g_user = ""; static const char* g_pass = "";
static void auth(const char*, const char*, char* wg, int, char* u, int ul, char* p, int pl) {
    (void)wg; std::snprintf(u, ul, "%s", g_user); std::snprintf(p, pl, "%s", g_pass);
}
static const char* tname(unsigned t) {
    switch (t) {
        case SMBC_WORKGROUP: return "WORKGROUP"; case SMBC_SERVER: return "SERVER"; case SMBC_FILE_SHARE: return "SHARE";
        case SMBC_PRINTER_SHARE: return "PRINTER"; case SMBC_COMMS_SHARE: return "COMMS"; case SMBC_IPC_SHARE: return "IPC";
        case SMBC_DIR: return "DIR"; case SMBC_FILE: return "FILE"; case SMBC_LINK: return "LINK";
    }
    return "?";
}
static std::string xattr(SMBCCTX* ctx, const std::string& url, const char* name) {
    char buf[1024] = {0};
    errno = 0;
    int n = smbc_getxattr(url.c_str(), name, buf, sizeof buf - 1);
    if (n < 0) return std::string("ERR(") + std::strerror(errno) + ")";
    (void)ctx;
    std::string s(buf);
    for (auto& c : s) if (c == '\n') c = ' ';
    return s;
}
int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: link_probe smb://host/share/dir [user pass]\n"); return 2; }
    if (argc >= 4) { g_user = argv[2]; g_pass = argv[3]; }
    if (smbc_init(auth, 0) != 0) { std::perror("smbc_init"); return 1; }
    std::string base = argv[1];
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    int dh = smbc_opendir(base.c_str());
    if (dh < 0) { std::printf("opendir %s: %s\n", base.c_str(), std::strerror(errno)); return 1; }
    std::printf("%-22s %-5s | %-5s %-6s | %-8s %-8s %-6s %-5s %-6s | %s\n", "name", "type", "attrs", "p2mode", "st_mode", "st_ino", "nlink", "dev", "size", "xattr dos_attr.mode / system.*");
    struct smbc_dirent* de;
    while ((de = smbc_readdir(dh)) != nullptr) {
        std::string name = de->name;
        if (name == "." || name == "..") continue;
        std::string url = base + "/" + name;
        // readdirplus2 needs a separate listing pass (the cursor is shared), so it is done below
        struct stat st; std::memset(&st, 0, sizeof st);
        errno = 0;
        int rc = smbc_stat(url.c_str(), &st);
        char sbuf[96];
        if (rc == 0) std::snprintf(sbuf, sizeof sbuf, "%07o  %-8llu %-6lu %-5llx %-6lld", (unsigned)st.st_mode, (unsigned long long)st.st_ino, (unsigned long)st.st_nlink, (unsigned long long)st.st_dev, (long long)st.st_size);
        else std::snprintf(sbuf, sizeof sbuf, "stat ERR %s", std::strerror(errno));
        std::string m = xattr(nullptr, url, "system.dos_attr.mode");
        std::string all = xattr(nullptr, url, "system.*");
        std::printf("%-22.22s %-5s | %-5s %-6s | %s | %s || %s\n", name.c_str(), tname(de->smbc_type), "-", "-", sbuf, m.c_str(), all.c_str());
    }
    smbc_closedir(dh);
    // second pass: readdirplus2 (attrs from the listing itself, plus the stat it fills)
    dh = smbc_opendir(base.c_str());
    if (dh >= 0) {
        std::printf("-- readdirplus2:\n");
        const struct libsmb_file_info* fi;
        struct stat st;
        while (true) {
            std::memset(&st, 0, sizeof st);
            fi = smbc_readdirplus2(dh, &st);
            if (!fi) break;
            std::string name = fi->name;
            if (name == "." || name == "..") continue;
            std::printf("%-22.22s attrs=0x%04x (%s%s%s%s) size=%llu st_mode=%07o st_ino=%llu nlink=%lu dev=%llx uid=%u gid=%u short=%s\n", name.c_str(), fi->attrs,
                (fi->attrs & 0x10) ? "DIR " : "", (fi->attrs & 0x400) ? "REPARSE " : "", (fi->attrs & 0x2) ? "HIDDEN " : "", (fi->attrs & 0x20) ? "ARCH" : "",
                (unsigned long long)fi->size, (unsigned)st.st_mode, (unsigned long long)st.st_ino, (unsigned long)st.st_nlink, (unsigned long long)st.st_dev, fi->uid, fi->gid,
                fi->short_name ? fi->short_name : "");
        }
        smbc_closedir(dh);
    }
    return 0;
}
