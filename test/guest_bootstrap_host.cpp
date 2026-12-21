#include "guest_bootstrap.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <limits.h>
#include <map>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

int failures = 0;

void Check(bool condition, const char *expression, int line) {
    if(condition) return;
    std::cerr << "guest_bootstrap_host.cpp:" << line
              << ": check failed: " << expression << '\n';
    failures++;
}

#define CHECK(expression) Check((expression), #expression, __LINE__)

std::map<std::string, std::string> ParseEnvironment(
        const std::vector<std::string> &environment) {
    std::map<std::string, std::string> result;
    for(const std::string &entry : environment) {
        const std::size_t equals = entry.find('=');
        CHECK(equals != std::string::npos);
        if(equals == std::string::npos) continue;
        const std::string name = entry.substr(0, equals);
        CHECK(result.count(name) == 0);
        result[name] = entry.substr(equals + 1);
    }
    return result;
}

bool Contains(const std::vector<std::string> &values,
              const std::string &value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

void TestConfiguredHomeDirectory() {
    using LC32GuestBootstrap::SelectConfiguredHomeDirectory;
    CHECK(SelectConfiguredHomeDirectory(
        "/explicit", "/outer", "/selected") == "/explicit");
    CHECK(SelectConfiguredHomeDirectory(
        "/explicit", nullptr, "/native") == "/explicit");
    CHECK(SelectConfiguredHomeDirectory(
        nullptr, "/outer", "/selected") == "/selected");
    CHECK(SelectConfiguredHomeDirectory(
        "", "/outer", "/selected") == "/selected");
    CHECK(SelectConfiguredHomeDirectory(
        "relative", "/outer", "/selected") == "/selected");
    CHECK(SelectConfiguredHomeDirectory(
        nullptr, nullptr, "/native").empty());
    CHECK(SelectConfiguredHomeDirectory(
        nullptr, "/outer", "relative").empty());
    CHECK(SelectConfiguredHomeDirectory(
        nullptr, "/outer", nullptr).empty());

    char selectedHome[] = "/selected";
    const std::string snapshot = SelectConfiguredHomeDirectory(
        nullptr, "/outer", selectedHome);
    selectedHome[1] = 'X';
    CHECK(snapshot == "/selected");
}

struct BundleLayoutFixture {
    std::string root;
    std::string home;
    std::string bundle;
    std::string executable;
    std::string alias;
    std::vector<std::pair<std::string, bool>> cleanup;

    BundleLayoutFixture() {
        char temporaryPath[] = "/private/tmp/lc32-bootstrap-XXXXXX";
        char *created = mkdtemp(temporaryPath);
        CHECK(created != nullptr);
        if(!created) return;
        root = created;
        home = root + "/Home";
        bundle = root + "/Game.app";
        executable = bundle + "/Game";
        alias = home + "/" + LC32GuestBootstrap::LegacyBundleAliasName;
        MakeDirectory(home);
        MakeDirectory(bundle);
        MakeFile(bundle + "/Info.plist");
        MakeFile(executable);
        Track(home + "/Game.app");
    }

    ~BundleLayoutFixture() {
        // Only remove the exact fixture entries, never follow symlinks or
        // recursively remove the directory supplied as a link's target.
        for(auto entry = cleanup.rbegin(); entry != cleanup.rend(); ++entry) {
            const int result = entry->second ?
                rmdir(entry->first.c_str()) : unlink(entry->first.c_str());
            CHECK(result == 0 || errno == ENOENT);
        }
        if(!root.empty()) CHECK(rmdir(root.c_str()) == 0);
    }

    void Track(const std::string &path, bool directory = false) {
        CHECK(!root.empty() && path.compare(0, root.size() + 1,
            root + "/") == 0);
        cleanup.emplace_back(path, directory);
    }

    void MakeDirectory(const std::string &path) {
        CHECK(mkdir(path.c_str(), 0700) == 0);
        Track(path, true);
    }

    void MakeFile(const std::string &path) {
        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(fd >= 0);
        if(fd >= 0) CHECK(close(fd) == 0);
        Track(path);
    }

    void MakeLink(const std::string &target, const std::string &path) {
        CHECK(symlink(target.c_str(), path.c_str()) == 0);
        Track(path);
    }

    bool MoveDirectory(const std::string &from, const std::string &to) {
        const int result = rename(from.c_str(), to.c_str());
        CHECK(result == 0);
        if(result != 0) return false;
        for(auto &entry : cleanup) {
            if(entry.first == from ||
                    entry.first.compare(0, from.size() + 1, from + "/") == 0) {
                entry.first.replace(0, from.size(), to);
            }
        }
        return true;
    }
};

std::string ReadLink(const std::string &path) {
    char value[PATH_MAX];
    const ssize_t length = readlink(path.c_str(), value, sizeof(value));
    CHECK(length >= 0);
    return length >= 0 ? std::string(value, static_cast<std::size_t>(length)) :
        std::string();
}

bool EntryExists(const std::string &path) {
    struct stat metadata = {};
    return lstat(path.c_str(), &metadata) == 0;
}

struct EntrySnapshot {
    bool exists = false;
    dev_t device = 0;
    ino_t inode = 0;
    mode_t mode = 0;
    uid_t owner = 0;
    gid_t group = 0;
};

EntrySnapshot SnapshotEntry(const std::string &path) {
    struct stat metadata = {};
    EntrySnapshot snapshot;
    if(lstat(path.c_str(), &metadata) != 0) return snapshot;
    snapshot.exists = true;
    snapshot.device = metadata.st_dev;
    snapshot.inode = metadata.st_ino;
    snapshot.mode = metadata.st_mode;
    snapshot.owner = metadata.st_uid;
    snapshot.group = metadata.st_gid;
    return snapshot;
}

bool SameEntryMetadata(const EntrySnapshot &left,
                       const EntrySnapshot &right) {
    return left.exists && right.exists &&
        left.device == right.device && left.inode == right.inode &&
        left.mode == right.mode && left.owner == right.owner &&
        left.group == right.group;
}

std::vector<std::string> DirectoryEntries(const std::string &path) {
    std::vector<std::string> entries;
    DIR *directory = opendir(path.c_str());
    CHECK(directory != nullptr);
    if(!directory) return entries;
    errno = 0;
    while(struct dirent *entry = readdir(directory)) {
        if(strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        entries.emplace_back(entry->d_name);
    }
    CHECK(errno == 0);
    CHECK(closedir(directory) == 0);
    std::sort(entries.begin(), entries.end());
    return entries;
}

std::string ReadFile(const std::string &path) {
    const int descriptor = open(path.c_str(), O_RDONLY);
    CHECK(descriptor >= 0);
    if(descriptor < 0) return {};
    std::string result;
    char buffer[256];
    for(;;) {
        const ssize_t count = read(descriptor, buffer, sizeof(buffer));
        if(count > 0) {
            result.append(buffer, static_cast<std::size_t>(count));
            continue;
        }
        CHECK(count == 0);
        break;
    }
    CHECK(close(descriptor) == 0);
    return result;
}

void WriteFile(const std::string &path, const std::string &content) {
    const int descriptor = open(path.c_str(), O_WRONLY | O_TRUNC);
    CHECK(descriptor >= 0);
    if(descriptor < 0) return;
    std::size_t offset = 0;
    while(offset < content.size()) {
        const ssize_t written = write(descriptor, content.data() + offset,
            content.size() - offset);
        CHECK(written > 0);
        if(written <= 0) break;
        offset += static_cast<std::size_t>(written);
    }
    CHECK(close(descriptor) == 0);
}

struct UmaskGuard {
    mode_t previous;
    explicit UmaskGuard(mode_t mask) : previous(umask(mask)) {}
    ~UmaskGuard() { (void)umask(previous); }
    UmaskGuard(const UmaskGuard &) = delete;
    UmaskGuard &operator=(const UmaskGuard &) = delete;
};

void CheckReportStage(
        const LC32GuestBootstrap::GuestCacheReport &report,
        const char *expected) {
    CHECK(report.stage != nullptr);
    CHECK(report.stage != nullptr &&
          strcmp(report.stage, expected) == 0);
}

void CheckCreatedDirectory(const std::string &path) {
    const EntrySnapshot snapshot = SnapshotEntry(path);
    CHECK(snapshot.exists);
    CHECK(S_ISDIR(snapshot.mode));
    CHECK(snapshot.owner == geteuid());
    CHECK((snapshot.mode & 0777) == 0700);
}

void TestConfiguredHomeResolution() {
    using LC32GuestBootstrap::SelectConfiguredHomeDirectory;
    BundleLayoutFixture fixture;
    if(fixture.root.empty()) return;
    const std::string homeLink = fixture.root + "/LongContainerPath";
    fixture.MakeLink(fixture.home, homeLink);
    CHECK(SelectConfiguredHomeDirectory(
        nullptr, "/outer", homeLink.c_str()) == homeLink);
    CHECK(SelectConfiguredHomeDirectory(
        nullptr, "/outer", homeLink.c_str(), false) == homeLink);
    CHECK(SelectConfiguredHomeDirectory(
        nullptr, "/outer", homeLink.c_str(), true) == fixture.home);
    CHECK(SelectConfiguredHomeDirectory(
        homeLink.c_str(), "/outer", fixture.bundle.c_str(), true) ==
        fixture.home);
    CHECK(SelectConfiguredHomeDirectory(
        homeLink.c_str(), nullptr, fixture.bundle.c_str(), false) == homeLink);
    CHECK(SelectConfiguredHomeDirectory(
        "relative", "/outer", homeLink.c_str(), true) == fixture.home);
    CHECK(SelectConfiguredHomeDirectory(
        nullptr, nullptr, homeLink.c_str(), true).empty());
    const std::string missing = fixture.root + "/MissingHome";
    CHECK(SelectConfiguredHomeDirectory(
        missing.c_str(), "/outer", homeLink.c_str(), true) == missing);
    CHECK(SelectConfiguredHomeDirectory(
        nullptr, "/outer", missing.c_str(), true) == missing);
}

void TestLegacyBundleLayout() {
    using LC32GuestBootstrap::EnsureLegacyBundleLayout;
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        fixture.Track(fixture.alias);
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, fixture.executable, 0x00070000) == 0);
        CHECK(ReadLink(fixture.alias) == "../Game.app");
        struct stat original = {};
        CHECK(lstat(fixture.alias.c_str(), &original) == 0);
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, fixture.executable, 0) == 0);
        struct stat repeated = {};
        CHECK(lstat(fixture.alias.c_str(), &repeated) == 0);
        CHECK(S_ISLNK(repeated.st_mode));
        CHECK(original.st_ino == repeated.st_ino);
    }
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        fixture.MakeLink(fixture.bundle, fixture.alias);
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, fixture.executable, 0) == 0);
        CHECK(ReadLink(fixture.alias) == "../Game.app");
    }
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        fixture.MakeLink("../Game.app", fixture.alias);
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, fixture.executable, 0) == 0);
        CHECK(ReadLink(fixture.alias) == "../Game.app");
    }
    for(int kind = 0; kind < 4; kind++) {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        if(kind == 0) {
            fixture.MakeFile(fixture.alias);
        } else if(kind == 1) {
            fixture.MakeDirectory(fixture.alias);
            fixture.MakeFile(fixture.alias + "/user-data");
        } else {
            fixture.MakeLink(kind == 2 ? fixture.root :
                fixture.root + "/missing-target", fixture.alias);
        }
        struct stat original = {};
        CHECK(lstat(fixture.alias.c_str(), &original) == 0);
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, fixture.executable, 0) == EEXIST);
        struct stat preserved = {};
        CHECK(lstat(fixture.alias.c_str(), &preserved) == 0);
        CHECK(original.st_ino == preserved.st_ino);
        CHECK(original.st_mode == preserved.st_mode);
        if(kind == 1) CHECK(EntryExists(fixture.alias + "/user-data"));
        if(kind >= 2) CHECK(ReadLink(fixture.alias) ==
            (kind == 2 ? fixture.root : fixture.root + "/missing-target"));
    }
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, fixture.executable, 0x00080000) == 0);
        CHECK(EnsureLegacyBundleLayout(
            "", fixture.executable, 0) == 0);
        CHECK(EnsureLegacyBundleLayout(
            "relative", fixture.executable, 0) == 0);
        CHECK(EnsureLegacyBundleLayout(
            "/", fixture.executable, 0) == 0);
        CHECK(EnsureLegacyBundleLayout(
            "/private/tmp/../..", fixture.executable, 0) == 0);
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, "/usr/bin/test", 0) == 0);
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, "Game.app/Game", 0) == 0);
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, fixture.bundle + "/missing", 0) == 0);
        CHECK(!EntryExists(fixture.alias));
        CHECK(unlink((fixture.bundle + "/Info.plist").c_str()) == 0);
        CHECK(EnsureLegacyBundleLayout(
            fixture.home, fixture.executable, 0) == 0);
        CHECK(!EntryExists(fixture.alias));
    }
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        CHECK(EnsureLegacyBundleLayout(
            fixture.root + "/missing-home", fixture.executable, 0) == ENOENT);
        const std::string homeLink = fixture.root + "/HomeLink";
        fixture.MakeLink(fixture.home, homeLink);
        CHECK(EnsureLegacyBundleLayout(homeLink, fixture.executable, 0) != 0);
        CHECK(!EntryExists(fixture.alias));
        CHECK(EnsureLegacyBundleLayout(
            fixture.root, fixture.executable, 0) == 0);
        CHECK(!EntryExists(fixture.root + "/" +
            LC32GuestBootstrap::LegacyBundleAliasName));
    }
}

void TestLiveContainerRelativeBundleLayout() {
    using LC32GuestBootstrap::EnsureLegacyBundleLayout;
    using LC32GuestBootstrap::SelectConfiguredHomeDirectory;
    BundleLayoutFixture fixture;
    if(fixture.root.empty()) return;
    const std::string container = fixture.root + "/Container";
    const std::string home = container + "/Data/Application/Selected";
    const std::string bundle = container + "/Documents/Applications/Game.app";
    const std::string alias = home + "/" + LC32GuestBootstrap::LegacyBundleAliasName;
    for(const char *directory : {"", "/Data", "/Data/Application",
            "/Data/Application/Selected", "/Documents", "/Documents/Applications",
            "/Documents/Applications/Game.app"}) {
        fixture.MakeDirectory(container + directory);
    }
    fixture.MakeFile(bundle + "/Info.plist");
    fixture.MakeFile(bundle + "/Game");
    fixture.Track(alias);
    fixture.Track(home + "/Game.app");

    // Different aliases of the common ancestor must not add spurious ".."
    // components. LiveContainer's HOME selects the guest container, not LC_HOME_PATH.
    const std::string containerAlias = fixture.root + "/ContainerAlias";
    fixture.MakeLink(container, containerAlias);
    const std::string homeSpelling = containerAlias + "/Data/Application/Selected";
    const std::string selected = SelectConfiguredHomeDirectory(
        nullptr, container.c_str(), homeSpelling.c_str());
    CHECK(selected == homeSpelling);
    CHECK(EnsureLegacyBundleLayout(selected, bundle + "/Game", 0) == 0);
    CHECK(ReadLink(alias) == "../../../Documents/Applications/Game.app");
    CHECK(ReadLink(home + "/Game.app") ==
        "../../../Documents/Applications/Game.app");
    CHECK(!EntryExists(container + "/" + LC32GuestBootstrap::LegacyBundleAliasName));

    // Reinstalling/moving the whole outer container must not break this link.
    const std::string moved = fixture.root + "/MovedContainer";
    if(!fixture.MoveDirectory(container, moved)) return;
    const std::string movedHome = moved + "/Data/Application/Selected";
    const std::string movedBundle = moved + "/Documents/Applications/Game.app";
    const std::string movedAlias = movedHome + "/" + LC32GuestBootstrap::LegacyBundleAliasName;
    struct stat followed = {}, expected = {}, original = {}, repeated = {};
    CHECK(stat(movedAlias.c_str(), &followed) == 0);
    CHECK(stat(movedBundle.c_str(), &expected) == 0);
    CHECK(followed.st_dev == expected.st_dev && followed.st_ino == expected.st_ino);
    CHECK(lstat(movedAlias.c_str(), &original) == 0);
    CHECK(EnsureLegacyBundleLayout(movedHome, movedBundle + "/Game", 0x70000) == 0);
    CHECK(lstat(movedAlias.c_str(), &repeated) == 0);
    CHECK(original.st_ino == repeated.st_ino);

    // A simulator's explicitly shortened HOME symlink is resolved first.
    const std::string shortHome = fixture.root + "/ShortHome";
    fixture.MakeLink(movedHome, shortHome);
    CHECK(EnsureLegacyBundleLayout(SelectConfiguredHomeDirectory(
        nullptr, moved.c_str(), shortHome.c_str(), true),
        movedBundle + "/Game", 0) == 0);
    CHECK(ReadLink(movedAlias) == "../../../Documents/Applications/Game.app");
    CHECK(ReadLink(movedHome + "/Game.app") ==
        "../../../Documents/Applications/Game.app");
}

void TestExecutableNamedBundleAlias() {
    using LC32GuestBootstrap::EnsureLegacyBundleLayout;
    for(const char *name : {"Death Rally", "LiveExec32"}) {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        // Installed bundle folders may be renamed independently of the binary.
        const std::string executable = fixture.bundle + "/" + name;
        const std::string alias = fixture.home + "/" + name + ".app";
        fixture.MakeFile(executable);
        fixture.Track(fixture.alias);
        fixture.Track(alias);
        CHECK(EnsureLegacyBundleLayout(fixture.home, executable, 0x80000) == 0);
        CHECK(!EntryExists(alias));
        CHECK(EnsureLegacyBundleLayout(fixture.home, executable, 0x20000) == 0);
        CHECK(ReadLink(alias) == "../Game.app");
        CHECK(EntryExists(alias + "/Info.plist"));
        CHECK(EntryExists(alias + "/" + name));
        struct stat before = {}, after = {};
        CHECK(lstat(alias.c_str(), &before) == 0);
        CHECK(EnsureLegacyBundleLayout(fixture.home, executable, 0) == 0);
        CHECK(lstat(alias.c_str(), &after) == 0);
        CHECK(before.st_ino == after.st_ino);
    }
    for(int kind = 0; kind < 6; ++kind) {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string alias = fixture.home + "/Game.app";
        fixture.Track(fixture.alias);
        if(kind == 0) fixture.MakeFile(alias);
        else if(kind == 1) {
            fixture.MakeDirectory(alias);
            fixture.MakeFile(alias + "/user-data");
        } else fixture.MakeLink(kind == 2 ? fixture.root :
            kind == 3 ? fixture.root + "/missing" :
            kind == 4 ? fixture.bundle : "../Game.app", alias);
        struct stat before = {}, after = {};
        CHECK(lstat(alias.c_str(), &before) == 0);
        CHECK(EnsureLegacyBundleLayout(fixture.home, fixture.executable, 0) ==
            (kind < 4 ? EEXIST : 0));
        CHECK(ReadLink(fixture.alias) == "../Game.app");
        CHECK(lstat(alias.c_str(), &after) == 0);
        if(kind != 4) CHECK(before.st_ino == after.st_ino);
        CHECK(before.st_mode == after.st_mode);
        if(kind == 1) CHECK(EntryExists(alias + "/user-data"));
        if(kind >= 2) CHECK(ReadLink(alias) == (kind == 2 ? fixture.root :
            kind == 3 ? fixture.root + "/missing" : "../Game.app"));
    }
}

void TestRelativeBundleComponents() {
    using LC32GuestBootstrap::EnsureLegacyBundleLayout;
    for(bool descendant : {false, true}) {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string bundle = descendant ? fixture.home + "/Game.app" :
            fixture.root + "/HomeGame.app";
        fixture.MakeDirectory(bundle);
        fixture.MakeFile(bundle + "/Info.plist");
        fixture.MakeFile(bundle + "/Game");
        fixture.Track(fixture.alias);
        CHECK(EnsureLegacyBundleLayout(fixture.home, bundle + "/Game", 0) == 0);
        if(descendant) {
            // Already at the original pre-iOS-8 location; no duplicate alias.
            CHECK(!EntryExists(fixture.alias));
        } else {
            CHECK(ReadLink(fixture.alias) == "../HomeGame.app");
        }
    }
}

void CheckOnlyManagedInnerEntry(const std::string &documents) {
    DIR *directory = opendir(documents.c_str());
    CHECK(directory != nullptr);
    if(!directory) return;
    unsigned entries = 0;
    while(struct dirent *entry = readdir(directory)) {
        if(strcmp(entry->d_name, ".") == 0 ||
           strcmp(entry->d_name, "..") == 0) continue;
        CHECK(strcmp(entry->d_name,
            LC32GuestBootstrap::LegacyBundleInnerAliasName) == 0);
        ++entries;
    }
    CHECK(entries == 1);
    CHECK(closedir(directory) == 0);
}

void TestManagedLegacyBundleLayout() {
    using LC32GuestBootstrap::EnsureLegacyBundleLayout;
    for(int initial = 0; initial < 4; ++initial) {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string documents = fixture.home + "/Documents";
        const std::string inner = documents + "/" +
            LC32GuestBootstrap::LegacyBundleInnerAliasName;
        fixture.MakeDirectory(documents);
        fixture.MakeLink(LC32GuestBootstrap::LegacyBundleManagedTarget,
                         fixture.alias);
        if(initial == 0) fixture.Track(inner);
        if(initial == 1) fixture.MakeLink(fixture.bundle, inner);
        if(initial == 2) fixture.MakeLink(fixture.root + "/removed.app", inner);
        if(initial == 3) fixture.MakeLink(fixture.executable, inner);
        struct stat outerBefore = {};
        CHECK(lstat(fixture.alias.c_str(), &outerBefore) == 0);
        CHECK(EnsureLegacyBundleLayout(fixture.home, fixture.executable, 0) == 0);
        CHECK(ReadLink(inner) == fixture.bundle);
        CHECK(ReadLink(fixture.alias) ==
            LC32GuestBootstrap::LegacyBundleManagedTarget);
        struct stat outerAfter = {}, innerBefore = {}, innerAfter = {};
        CHECK(lstat(fixture.alias.c_str(), &outerAfter) == 0);
        CHECK(outerAfter.st_ino == outerBefore.st_ino);
        CHECK(lstat(inner.c_str(), &innerBefore) == 0);
        CHECK(EnsureLegacyBundleLayout(fixture.home, fixture.executable, 0) == 0);
        CHECK(lstat(inner.c_str(), &innerAfter) == 0);
        CHECK(innerAfter.st_ino == innerBefore.st_ino);
        CHECK(EntryExists(fixture.executable));
        struct stat followed = {}, bundle = {};
        CHECK(stat(fixture.alias.c_str(), &followed) == 0);
        CHECK(stat(fixture.bundle.c_str(), &bundle) == 0);
        CHECK(followed.st_dev == bundle.st_dev && followed.st_ino == bundle.st_ino);
        CheckOnlyManagedInnerEntry(documents);
        // Installer-owned layouts cannot create new entries at HOME's root.
        CHECK(!EntryExists(fixture.home + "/Game.app"));
    }
    for(int conflict = 0; conflict < 2; ++conflict) {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string documents = fixture.home + "/Documents";
        const std::string inner = documents + "/" +
            LC32GuestBootstrap::LegacyBundleInnerAliasName;
        fixture.MakeDirectory(documents);
        fixture.MakeLink(LC32GuestBootstrap::LegacyBundleManagedTarget,
                         fixture.alias);
        if(conflict == 0) fixture.MakeFile(inner);
        else {
            fixture.MakeDirectory(inner);
            fixture.MakeFile(inner + "/user-data");
        }
        struct stat before = {}, after = {};
        CHECK(lstat(inner.c_str(), &before) == 0);
        CHECK(EnsureLegacyBundleLayout(fixture.home, fixture.executable, 0) == EEXIST);
        CHECK(lstat(inner.c_str(), &after) == 0);
        CHECK(before.st_ino == after.st_ino && before.st_mode == after.st_mode);
        if(conflict == 1) CHECK(EntryExists(inner + "/user-data"));
    }
    for(int kind = 0; kind < 3; ++kind) {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string documents = fixture.home + "/Documents";
        const std::string outside = fixture.root + "/Outside";
        fixture.MakeDirectory(outside);
        if(kind == 1) fixture.MakeLink(outside, documents);
        if(kind == 2) fixture.MakeFile(documents);
        fixture.MakeLink(LC32GuestBootstrap::LegacyBundleManagedTarget,
                         fixture.alias);
        CHECK(EnsureLegacyBundleLayout(fixture.home, fixture.executable, 0) != 0);
        CHECK(!EntryExists(outside + "/" +
            LC32GuestBootstrap::LegacyBundleInnerAliasName));
        CHECK(ReadLink(fixture.alias) ==
            LC32GuestBootstrap::LegacyBundleManagedTarget);
    }
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string documents = fixture.home + "/Documents";
        fixture.MakeDirectory(documents);
        fixture.MakeLink("Documents/./.LiveExec32.app", fixture.alias);
        CHECK(EnsureLegacyBundleLayout(fixture.home, fixture.executable, 0) == EEXIST);
        CHECK(!EntryExists(documents + "/" +
            LC32GuestBootstrap::LegacyBundleInnerAliasName));
    }
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string documents = fixture.home + "/Documents";
        fixture.MakeDirectory(documents);
        fixture.MakeLink(LC32GuestBootstrap::LegacyBundleManagedTarget,
                         fixture.alias);
        CHECK(EnsureLegacyBundleLayout(fixture.home, fixture.executable, 0x80000) == 0);
        CHECK(!EntryExists(documents + "/" +
            LC32GuestBootstrap::LegacyBundleInnerAliasName));
    }
}

void TestEnvironmentSelection() {
    char ignored[] = "PATH=/usr/bin";
    char firstDuplicate[] = "LC32_GUEST_ENV_FEATURE=first";
    char empty[] = "LC32_GUEST_ENV_EMPTY=";
    char explicitDyld[] = "LC32_GUEST_ENV_DYLD_PRINT_ENV=1";
    char secondDuplicate[] = "LC32_GUEST_ENV_FEATURE=second";
    char missingName[] = "LC32_GUEST_ENV_=value";
    char invalidName[] = "LC32_GUEST_ENV_BAD-NAME=value";
    char missingEquals[] = "LC32_GUEST_ENV_NO_EQUALS";
    char *source[] = {
        ignored,
        firstDuplicate,
        empty,
        explicitDyld,
        secondDuplicate,
        missingName,
        invalidName,
        missingEquals,
        nullptr,
    };

    LC32GuestBootstrap::EnvironmentSelection selection =
        LC32GuestBootstrap::CollectEnvironment(source);
    CHECK(selection.values.size() == 3);
    CHECK(selection.values.count("PATH") == 0);
    CHECK(selection.values.at("FEATURE") == "second");
    CHECK(selection.values.at("EMPTY").empty());
    CHECK(selection.values.at("DYLD_PRINT_ENV") == "1");
    CHECK(selection.rejectedSourceNames.size() == 3);
    CHECK(Contains(selection.rejectedSourceNames, "LC32_GUEST_ENV_"));
    CHECK(Contains(selection.rejectedSourceNames,
                   "LC32_GUEST_ENV_BAD-NAME"));
    CHECK(Contains(selection.rejectedSourceNames,
                   "LC32_GUEST_ENV_NO_EQUALS"));

    LC32GuestBootstrap::EnvironmentSelection emptySelection =
        LC32GuestBootstrap::CollectEnvironment(nullptr);
    CHECK(emptySelection.values.empty());
    CHECK(emptySelection.rejectedSourceNames.empty());
}

void TestEnvironmentFinalization() {
    char home[] = "LC32_GUEST_ENV_HOME=/spoofed";
    char trace[] = "LC32_GUEST_ENV_LC32_OBJC_TRACE=forwarded";
    char threads[] = "LC32_GUEST_ENV_NATIVE_GUEST_THREADS=spoofed";
    char sharedRegion[] = "LC32_GUEST_ENV_DYLD_SHARED_REGION=spoofed";
    char custom[] = "LC32_GUEST_ENV_CUSTOM=value";
    char *source[] = {
        home, trace, threads, sharedRegion, custom, nullptr,
    };

    std::vector<std::string> overridden;
    const std::vector<std::string> finalized =
        LC32GuestBootstrap::FinalizeEnvironment(
            LC32GuestBootstrap::CollectEnvironment(source),
            "/var/mobile", "0", &overridden);
    const std::map<std::string, std::string> values =
        ParseEnvironment(finalized);

    CHECK(values.at("HOME") == "/var/mobile");
    // The trace name is now an ordinary forwarded value, not a launcher
    // setting. Guest tracing itself is configured at compile time.
    CHECK(values.at("LC32_OBJC_TRACE") == "forwarded");
    CHECK(values.at("NATIVE_GUEST_THREADS") == "0");
    CHECK(values.at("DYLD_SHARED_REGION") == "private");
    CHECK(values.at("CUSTOM") == "value");
    CHECK(overridden.size() == 3);
    CHECK(Contains(overridden, "HOME"));
    CHECK(!Contains(overridden, "LC32_OBJC_TRACE"));
    CHECK(Contains(overridden, "NATIVE_GUEST_THREADS"));
    CHECK(Contains(overridden, "DYLD_SHARED_REGION"));
}

void TestDyldPrintOptIn() {
    char unrelated[] = "LC32_GUEST_ENV_APPLICATION_MODE=test";
    char hostTrace[] = "LC32_OBJC_TRACE=1";
    char *defaultSource[] = {unrelated, hostTrace, nullptr};
    const std::vector<std::string> defaults =
        LC32GuestBootstrap::FinalizeEnvironment(
            LC32GuestBootstrap::CollectEnvironment(defaultSource),
            "/var/mobile", "0");
    CHECK(ParseEnvironment(defaults).count("LC32_OBJC_TRACE") == 0);
    for(const std::string &entry : defaults) {
        CHECK(entry.compare(0, std::strlen("DYLD_PRINT_"),
                            "DYLD_PRINT_") != 0);
    }

    char printEnvironment[] =
        "LC32_GUEST_ENV_DYLD_PRINT_ENV=1";
    char printInitializers[] =
        "LC32_GUEST_ENV_DYLD_PRINT_INITIALIZERS=1";
    char *optInSource[] = {
        printEnvironment, printInitializers, nullptr,
    };
    const std::map<std::string, std::string> optedIn =
        ParseEnvironment(LC32GuestBootstrap::FinalizeEnvironment(
            LC32GuestBootstrap::CollectEnvironment(optInSource),
            "/var/mobile", "0"));
    CHECK(optedIn.at("DYLD_PRINT_ENV") == "1");
    CHECK(optedIn.at("DYLD_PRINT_INITIALIZERS") == "1");
}

struct MaterializedStack {
    std::uint32_t base;
    std::vector<unsigned char> bytes;

    std::uint32_t ReadWord(std::uint32_t address) const {
        CHECK(address >= base);
        const std::size_t offset = address - base;
        CHECK(offset <= bytes.size());
        CHECK(bytes.size() - std::min(offset, bytes.size()) >=
              sizeof(std::uint32_t));
        if(offset > bytes.size() ||
                bytes.size() - offset < sizeof(std::uint32_t)) {
            return 0;
        }
        std::uint32_t value = 0;
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    }

    std::string ReadString(std::uint32_t address) const {
        CHECK(address >= base);
        const std::size_t offset = address - base;
        CHECK(offset < bytes.size());
        if(offset >= bytes.size()) return {};
        const auto begin = bytes.begin() + static_cast<std::ptrdiff_t>(offset);
        const auto terminator = std::find(begin, bytes.end(), 0);
        CHECK(terminator != bytes.end());
        return std::string(begin, terminator);
    }
};

MaterializedStack Materialize(
        std::uint32_t stackBase,
        std::uint32_t stackSize,
        const LC32GuestBootstrap::InitialStackImage &image) {
    MaterializedStack result{stackBase,
                             std::vector<unsigned char>(stackSize, 0xa5)};
    for(const LC32GuestBootstrap::InitialStackString &string : image.strings) {
        CHECK(string.address >= stackBase);
        const std::size_t offset = string.address - stackBase;
        const std::size_t byteCount = string.value.size() + 1;
        CHECK(offset <= result.bytes.size());
        CHECK(offset <= result.bytes.size() &&
              byteCount <= result.bytes.size() - offset);
        if(offset <= result.bytes.size() &&
                byteCount <= result.bytes.size() - offset) {
            std::memcpy(result.bytes.data() + offset,
                        string.value.data(), byteCount);
            CHECK(result.bytes[offset + string.value.size()] == 0);
        }
    }

    CHECK(image.stackPointer >= stackBase);
    const std::size_t tableOffset = image.stackPointer - stackBase;
    const std::size_t tableBytes =
        image.words.size() * sizeof(std::uint32_t);
    CHECK(tableOffset <= result.bytes.size());
    CHECK(tableOffset <= result.bytes.size() &&
          tableBytes <= result.bytes.size() - tableOffset);
    if(tableOffset <= result.bytes.size() &&
            tableBytes <= result.bytes.size() - tableOffset) {
        std::memcpy(result.bytes.data() + tableOffset,
                    image.words.data(), tableBytes);
    }
    return result;
}

void CheckStringTable(
        const MaterializedStack &stack,
        std::uint32_t &cursor,
        const std::vector<std::string> &expected) {
    for(const std::string &value : expected) {
        const std::uint32_t address = stack.ReadWord(cursor);
        CHECK(address != 0);
        CHECK(stack.ReadString(address) == value);
        cursor += sizeof(std::uint32_t);
    }
    CHECK(stack.ReadWord(cursor) == 0);
    cursor += sizeof(std::uint32_t);
}

void CheckStackLayout(
        std::uint32_t stackBase,
        std::uint32_t stackSize,
        std::uint32_t executableAddress,
        const std::vector<std::string> &arguments,
        const std::vector<std::string> &environment,
        const std::vector<std::string> &apple,
        const LC32GuestBootstrap::InitialStackImage &image) {
    const std::size_t expectedWordCount =
        2 + arguments.size() + 1 + environment.size() + 1 +
        apple.size() + 1;
    CHECK(image.stackPointer % 16 == 0);
    CHECK(image.stackPointer >= stackBase);
    CHECK(static_cast<std::uint64_t>(image.stackPointer) +
              expectedWordCount * sizeof(std::uint32_t) <=
          static_cast<std::uint64_t>(stackBase) + stackSize);
    CHECK(image.words.size() == expectedWordCount);

    const MaterializedStack stack = Materialize(stackBase, stackSize, image);
    std::uint32_t cursor = image.stackPointer;
    CHECK(stack.ReadWord(cursor) == executableAddress);
    cursor += sizeof(std::uint32_t);
    CHECK(stack.ReadWord(cursor) == arguments.size());
    cursor += sizeof(std::uint32_t);
    CheckStringTable(stack, cursor, arguments);
    CheckStringTable(stack, cursor, environment);
    CheckStringTable(stack, cursor, apple);
    CHECK(cursor == image.stackPointer +
          expectedWordCount * sizeof(std::uint32_t));
}

void TestArgumentCountsAndAlignment() {
    constexpr std::uint32_t stackBase = 0x70000000;
    constexpr std::uint32_t stackSize = 0x20000;
    constexpr std::uint32_t executableAddress = 0x11000000;
    const std::vector<std::string> environment = {
        "HOME=/var/mobile", "EMPTY=",
    };
    const std::vector<std::string> apple = {
        "/Applications/Test.app/Test", "pfz=0xffffffff",
    };

    for(std::size_t count = 0; count <= 8; count++) {
        std::vector<std::string> arguments;
        for(std::size_t index = 0; index < count; index++) {
            arguments.push_back("argument-" + std::to_string(index));
        }
        LC32GuestBootstrap::InitialStackImage image;
        std::string error = "stale";
        CHECK(LC32GuestBootstrap::BuildInitialStackImage(
            stackBase, stackSize, executableAddress,
            arguments, environment, apple, &image, &error));
        CHECK(error.empty());
        CheckStackLayout(stackBase, stackSize, executableAddress,
                         arguments, environment, apple, image);
    }
}

void TestLargeArgumentVector() {
    constexpr std::uint32_t stackBase = 0x71000000;
    constexpr std::uint32_t stackSize = 0x200000;
    std::vector<std::string> arguments;
    arguments.reserve(1500);
    for(std::size_t index = 0; index < 1500; index++) {
        arguments.push_back("arg-" + std::to_string(index));
    }
    const std::vector<std::string> environment = {"HOME=/var/mobile"};
    const std::vector<std::string> apple = {"/Test"};
    LC32GuestBootstrap::InitialStackImage image;
    std::string error;
    CHECK(LC32GuestBootstrap::BuildInitialStackImage(
        stackBase, stackSize, 0x11000000,
        arguments, environment, apple, &image, &error));
    CHECK(error.empty());
    CheckStackLayout(stackBase, stackSize, 0x11000000,
                     arguments, environment, apple, image);
}

void TestLongAndEmptyStrings() {
    constexpr std::uint32_t stackBase = 0x72000000;
    constexpr std::uint32_t stackSize = 0x100000;
    const std::string longArgument(128 * 1024, 'a');
    const std::string longEnvironment =
        "LONG=" + std::string(96 * 1024, 'e');
    const std::vector<std::string> arguments = {"", longArgument};
    const std::vector<std::string> environment = {"EMPTY=", longEnvironment};
    const std::vector<std::string> apple = {""};
    LC32GuestBootstrap::InitialStackImage image;
    std::string error;
    CHECK(LC32GuestBootstrap::BuildInitialStackImage(
        stackBase, stackSize, 0x11000000,
        arguments, environment, apple, &image, &error));
    CHECK(error.empty());
    CheckStackLayout(stackBase, stackSize, 0x11000000,
                     arguments, environment, apple, image);
}

void TestStackExhaustion() {
    LC32GuestBootstrap::InitialStackImage image;
    image.stackPointer = 0x12345678;
    image.strings.push_back({0x1000, "sentinel"});
    image.words.push_back(0xabcdef01);
    std::string error;

    CHECK(!LC32GuestBootstrap::BuildInitialStackImage(
        0x73000000, 0x1000, 0x11000000,
        {}, {}, {}, &image, &error));
    CHECK(!error.empty());
    CHECK(image.stackPointer == 0x12345678);
    CHECK(image.strings.size() == 1);
    CHECK(image.strings.front().value == "sentinel");
    CHECK(image.words.size() == 1);
    CHECK(image.words.front() == 0xabcdef01);

    error.clear();
    const std::vector<std::string> oversized = {
        std::string(0x3000, 'x'),
    };
    CHECK(!LC32GuestBootstrap::BuildInitialStackImage(
        0x73000000, 0x2000, 0x11000000,
        oversized, {}, {}, &image, &error, 0));
    CHECK(!error.empty());

    error.clear();
    CHECK(!LC32GuestBootstrap::BuildInitialStackImage(
        0xfffffffe, 1, 0x11000000,
        {}, {}, {}, &image, &error, 0));
    CHECK(!error.empty());
}

void TestGuestCacheInspectMissingLibrary() {
    using namespace LC32GuestBootstrap;
    BundleLayoutFixture fixture;
    if(fixture.root.empty()) return;
    const std::string library = fixture.home + "/Library";

    const GuestCacheReport report =
        EnsureGuestCacheDirectory(fixture.home, false);
    CHECK(report.hostHome == fixture.home);
    CHECK(report.outcome == GuestCacheOutcome::Missing);
    CheckReportStage(report, "library");
    CHECK(report.error == ENOENT);
    CHECK(!report.libraryExisted);
    CHECK(!report.cachesExisted);
    CHECK(!report.createdLibrary);
    CHECK(!report.createdCaches);
    CHECK(report.homeUid == static_cast<unsigned>(geteuid()));
    CHECK(!EntryExists(library));
    CHECK(DirectoryEntries(fixture.home).empty());
}

void TestGuestCacheInspectMissingCaches() {
    using namespace LC32GuestBootstrap;
    BundleLayoutFixture fixture;
    if(fixture.root.empty()) return;
    const std::string library = fixture.home + "/Library";
    fixture.MakeDirectory(library);
    const EntrySnapshot libraryBefore = SnapshotEntry(library);

    const GuestCacheReport report =
        EnsureGuestCacheDirectory(fixture.home, false);
    CHECK(report.outcome == GuestCacheOutcome::Missing);
    CheckReportStage(report, "caches");
    CHECK(report.error == ENOENT);
    CHECK(report.libraryExisted);
    CHECK(!report.cachesExisted);
    CHECK(!report.createdLibrary);
    CHECK(!report.createdCaches);
    CHECK(report.libraryUid == static_cast<unsigned>(geteuid()));
    CHECK(report.libraryMode ==
          static_cast<unsigned>(libraryBefore.mode & 0777));
    CHECK(SameEntryMetadata(libraryBefore, SnapshotEntry(library)));
    CHECK(DirectoryEntries(fixture.home) ==
          std::vector<std::string>{"Library"});
    CHECK(DirectoryEntries(library).empty());
}

void TestGuestCacheRepairCachesIdempotent() {
    using namespace LC32GuestBootstrap;
    BundleLayoutFixture fixture;
    if(fixture.root.empty()) return;
    const std::string library = fixture.home + "/Library";
    const std::string caches = library + "/Caches";
    fixture.MakeDirectory(library);
    fixture.Track(caches, true);
    const EntrySnapshot libraryBefore = SnapshotEntry(library);

    const GuestCacheReport created =
        EnsureGuestCacheDirectory(fixture.home, true);
    CHECK(created.outcome == GuestCacheOutcome::Created);
    CheckReportStage(created, "caches");
    CHECK(created.error == 0);
    CHECK(created.libraryExisted);
    CHECK(!created.cachesExisted);
    CHECK(!created.createdLibrary);
    CHECK(created.createdCaches);
    CHECK(created.cachesUid == static_cast<unsigned>(geteuid()));
    CHECK(created.cachesMode == 0700u);
    CheckCreatedDirectory(caches);
    CHECK(SameEntryMetadata(libraryBefore, SnapshotEntry(library)));
    CHECK(DirectoryEntries(fixture.home) ==
          std::vector<std::string>{"Library"});
    CHECK(DirectoryEntries(library) ==
          std::vector<std::string>{"Caches"});
    CHECK(DirectoryEntries(caches).empty());

    const EntrySnapshot cachesBefore = SnapshotEntry(caches);
    const GuestCacheReport repeated =
        EnsureGuestCacheDirectory(fixture.home, true);
    CHECK(repeated.outcome == GuestCacheOutcome::Ready);
    CheckReportStage(repeated, "caches");
    CHECK(repeated.error == 0);
    CHECK(repeated.libraryExisted);
    CHECK(repeated.cachesExisted);
    CHECK(!repeated.createdLibrary);
    CHECK(!repeated.createdCaches);
    CHECK(repeated.cachesMode == 0700u);
    CHECK(SameEntryMetadata(cachesBefore, SnapshotEntry(caches)));
    CHECK(SameEntryMetadata(libraryBefore, SnapshotEntry(library)));
    CHECK(DirectoryEntries(library) ==
          std::vector<std::string>{"Caches"});
}

void TestGuestCacheRepairCreatesLibraryAndCaches() {
    using namespace LC32GuestBootstrap;
    BundleLayoutFixture fixture;
    if(fixture.root.empty()) return;
    const std::string library = fixture.home + "/Library";
    const std::string caches = library + "/Caches";
    fixture.Track(library, true);
    fixture.Track(caches, true);

    const GuestCacheReport report =
        EnsureGuestCacheDirectory(fixture.home, true);
    CHECK(report.outcome == GuestCacheOutcome::Created);
    CheckReportStage(report, "caches");
    CHECK(report.error == 0);
    CHECK(!report.libraryExisted);
    CHECK(!report.cachesExisted);
    CHECK(report.createdLibrary);
    CHECK(report.createdCaches);
    CHECK(report.libraryUid == static_cast<unsigned>(geteuid()));
    CHECK(report.cachesUid == static_cast<unsigned>(geteuid()));
    CHECK(report.libraryMode == 0700u);
    CHECK(report.cachesMode == 0700u);
    CheckCreatedDirectory(library);
    CheckCreatedDirectory(caches);
    CHECK(DirectoryEntries(fixture.home) ==
          std::vector<std::string>{"Library"});
    CHECK(DirectoryEntries(library) ==
          std::vector<std::string>{"Caches"});
    CHECK(DirectoryEntries(caches).empty());
}

void TestGuestCachePreservesExistingCaches() {
    using namespace LC32GuestBootstrap;
    BundleLayoutFixture fixture;
    if(fixture.root.empty()) return;
    const std::string library = fixture.home + "/Library";
    const std::string caches = library + "/Caches";
    const std::string sentinel = caches + "/sentinel";
    fixture.MakeDirectory(library);
    fixture.MakeDirectory(caches);
    fixture.MakeFile(sentinel);
    CHECK(chmod(library.c_str(), 0750) == 0);
    CHECK(chmod(caches.c_str(), 0710) == 0);
    WriteFile(sentinel, "cache sentinel contents\n");

    const EntrySnapshot libraryBefore = SnapshotEntry(library);
    const EntrySnapshot cachesBefore = SnapshotEntry(caches);
    const EntrySnapshot sentinelBefore = SnapshotEntry(sentinel);
    const GuestCacheReport report =
        EnsureGuestCacheDirectory(fixture.home, true);
    CHECK(report.outcome == GuestCacheOutcome::Ready);
    CheckReportStage(report, "caches");
    CHECK(report.error == 0);
    CHECK(report.libraryExisted);
    CHECK(report.cachesExisted);
    CHECK(!report.createdLibrary);
    CHECK(!report.createdCaches);
    CHECK(report.libraryMode == 0750u);
    CHECK(report.cachesMode == 0710u);
    CHECK(SameEntryMetadata(libraryBefore, SnapshotEntry(library)));
    CHECK(SameEntryMetadata(cachesBefore, SnapshotEntry(caches)));
    CHECK(SameEntryMetadata(sentinelBefore, SnapshotEntry(sentinel)));
    CHECK(ReadFile(sentinel) == "cache sentinel contents\n");
    CHECK(DirectoryEntries(library) ==
          std::vector<std::string>{"Caches"});
    CHECK(DirectoryEntries(caches) ==
          std::vector<std::string>{"sentinel"});
}

void TestGuestCacheEntryTypeRefusals() {
    using namespace LC32GuestBootstrap;
    for(int kind = 0; kind < 4; ++kind) {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string library = fixture.home + "/Library";
        const std::string caches = library + "/Caches";
        const std::string outside = fixture.root + "/Outside";
        const bool conflictAtLibrary = kind < 2;
        const bool conflictIsSymlink = (kind % 2) != 0;
        fixture.MakeDirectory(outside);
        if(conflictAtLibrary) {
            if(conflictIsSymlink) fixture.MakeLink(outside, library);
            else fixture.MakeFile(library);
        } else {
            fixture.MakeDirectory(library);
            if(conflictIsSymlink) fixture.MakeLink(outside, caches);
            else fixture.MakeFile(caches);
        }
        const std::string conflict =
            conflictAtLibrary ? library : caches;
        const EntrySnapshot conflictBefore = SnapshotEntry(conflict);
        const EntrySnapshot homeBefore = SnapshotEntry(fixture.home);
        const EntrySnapshot libraryBefore = conflictAtLibrary ?
            EntrySnapshot{} : SnapshotEntry(library);
        const std::string linkTargetBefore = conflictIsSymlink ?
            ReadLink(conflict) : std::string();
        if(conflictIsSymlink) {
            CHECK(linkTargetBefore == outside);
        }

        for(bool createIfMissing : {false, true}) {
            const GuestCacheReport report = EnsureGuestCacheDirectory(
                fixture.home, createIfMissing);
            CHECK(report.outcome == GuestCacheOutcome::Failed);
            CheckReportStage(report,
                conflictAtLibrary ? "library" : "caches");
            if(conflictIsSymlink) {
                CHECK(report.error == ELOOP ||
                      report.error == ENOTDIR);
            } else {
                CHECK(report.error == ENOTDIR);
            }
            CHECK(!report.createdLibrary);
            CHECK(!report.createdCaches);
            CHECK(report.libraryExisted == !conflictAtLibrary);
            CHECK(!report.cachesExisted);
            CHECK(SameEntryMetadata(
                conflictBefore, SnapshotEntry(conflict)));
            CHECK(SameEntryMetadata(
                homeBefore, SnapshotEntry(fixture.home)));
            if(conflictIsSymlink) {
                CHECK(ReadLink(conflict) == linkTargetBefore);
            } else {
                CHECK(S_ISREG(conflictBefore.mode));
            }
            if(conflictAtLibrary) {
                CHECK(DirectoryEntries(fixture.home) ==
                      std::vector<std::string>{"Library"});
            } else {
                CHECK(SameEntryMetadata(
                    libraryBefore, SnapshotEntry(library)));
                CHECK(DirectoryEntries(fixture.home) ==
                      std::vector<std::string>{"Library"});
                CHECK(DirectoryEntries(library) ==
                      std::vector<std::string>{"Caches"});
            }
            CHECK(DirectoryEntries(outside).empty());
        }
    }
}

void TestGuestCachePolicyGuards() {
    using namespace LC32GuestBootstrap;
    CHECK(IsGuestCacheHomeOwnerEligible(501, 501));
    CHECK(!IsGuestCacheHomeOwnerEligible(501, 502));
    CHECK(!IsGuestCacheHomeOwnerEligible(501, 0));
    CHECK(!IsGuestCacheHomeOwnerEligible(0, 0));

    BundleLayoutFixture fixture;
    if(fixture.root.empty()) return;
    const std::string homeLink = fixture.root + "/HomeLink";
    fixture.MakeLink(fixture.home, homeLink);
    const std::string homeFile = fixture.root + "/HomeFile";
    fixture.MakeFile(homeFile);
    const EntrySnapshot homeFileBefore = SnapshotEntry(homeFile);

    const std::pair<const char *, int> guardCases[] = {
        {"", EINVAL},
        {"/", EPERM},
        {"relative", EINVAL},
        {"relative/Home", EINVAL},
        {"/private/var/mobile", EPERM},
        {"/var/mobile", EPERM},
    };
    for(const auto &guard : guardCases) {
        for(bool createIfMissing : {false, true}) {
            const GuestCacheReport report = EnsureGuestCacheDirectory(
                guard.first, createIfMissing);
            CHECK(report.outcome == GuestCacheOutcome::Skipped);
            CheckReportStage(report, "policy");
            CHECK(report.error == guard.second);
            CHECK(!report.createdLibrary);
            CHECK(!report.createdCaches);
        }
    }
    for(const std::string &invalid : {
            fixture.home + "/",
            fixture.home + "//",
            fixture.home + "/.",
            fixture.home + "/..",
            fixture.home + "/../Home",
            fixture.root + "/./Home"}) {
        for(bool createIfMissing : {false, true}) {
            const GuestCacheReport report =
                EnsureGuestCacheDirectory(invalid, createIfMissing);
            CHECK(report.outcome == GuestCacheOutcome::Skipped);
            CheckReportStage(report, "policy");
            CHECK(report.error == EINVAL);
        }
    }

    const std::string missingHome = fixture.root + "/MissingHome";
    for(bool createIfMissing : {false, true}) {
        const GuestCacheReport report =
            EnsureGuestCacheDirectory(missingHome, createIfMissing);
        CHECK(report.outcome == GuestCacheOutcome::Failed);
        CheckReportStage(report, "home");
        CHECK(report.error == ENOENT);
        CHECK(!report.createdLibrary);
        CHECK(!report.createdCaches);
        CHECK(!EntryExists(missingHome));
    }
    for(bool createIfMissing : {false, true}) {
        const GuestCacheReport report =
            EnsureGuestCacheDirectory(homeLink, createIfMissing);
        CHECK(report.outcome == GuestCacheOutcome::Failed);
        CheckReportStage(report, "home");
        CHECK(report.error == ELOOP || report.error == ENOTDIR);
        CHECK(!report.createdLibrary);
        CHECK(!report.createdCaches);
    }
    CHECK(ReadLink(homeLink) == fixture.home);
    CHECK(DirectoryEntries(fixture.home).empty());

    for(bool createIfMissing : {false, true}) {
        const GuestCacheReport report =
            EnsureGuestCacheDirectory(homeFile, createIfMissing);
        CHECK(report.outcome == GuestCacheOutcome::Failed);
        CheckReportStage(report, "home");
        CHECK(report.error == ENOTDIR);
        CHECK(!report.createdLibrary);
        CHECK(!report.createdCaches);
    }
    CHECK(SameEntryMetadata(homeFileBefore, SnapshotEntry(homeFile)));
    CHECK(DirectoryEntries(fixture.home).empty());
    CHECK(DirectoryEntries(fixture.root) ==
          (std::vector<std::string>{
              "Game.app", "Home", "HomeFile", "HomeLink"}));
}

void TestGuestCacheRestrictiveUmask() {
    using namespace LC32GuestBootstrap;
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string library = fixture.home + "/Library";
        const std::string caches = library + "/Caches";
        fixture.Track(library, true);
        fixture.Track(caches, true);
        const EntrySnapshot homeBefore = SnapshotEntry(fixture.home);

        GuestCacheReport report;
        {
            UmaskGuard mask(0777);
            report = EnsureGuestCacheDirectory(fixture.home, true);
        }
        CHECK(report.outcome == GuestCacheOutcome::Created);
        CheckReportStage(report, "caches");
        CHECK(report.error == 0);
        CHECK(report.createdLibrary);
        CHECK(report.createdCaches);
        CHECK(report.libraryMode == 0700u);
        CHECK(report.cachesMode == 0700u);
        CheckCreatedDirectory(library);
        CheckCreatedDirectory(caches);
        CHECK((SnapshotEntry(fixture.home).mode & 0777) ==
              (homeBefore.mode & 0777));
        CHECK(DirectoryEntries(library) ==
              std::vector<std::string>{"Caches"});
    }
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string library = fixture.home + "/Library";
        const std::string caches = library + "/Caches";
        fixture.MakeDirectory(library);
        CHECK(chmod(library.c_str(), 0750) == 0);
        fixture.Track(caches, true);
        const EntrySnapshot libraryBefore = SnapshotEntry(library);

        GuestCacheReport report;
        {
            UmaskGuard mask(0777);
            report = EnsureGuestCacheDirectory(fixture.home, true);
        }
        CHECK(report.outcome == GuestCacheOutcome::Created);
        CheckReportStage(report, "caches");
        CHECK(report.error == 0);
        CHECK(report.libraryExisted);
        CHECK(!report.cachesExisted);
        CHECK(!report.createdLibrary);
        CHECK(report.createdCaches);
        CHECK(report.libraryMode == 0750u);
        CHECK(report.cachesMode == 0700u);
        CheckCreatedDirectory(caches);
        CHECK(SameEntryMetadata(libraryBefore, SnapshotEntry(library)));
        CHECK(DirectoryEntries(library) ==
              std::vector<std::string>{"Caches"});
    }
}

void TestGuestCacheReadOnlyDirectories() {
    using namespace LC32GuestBootstrap;
    if(geteuid() == 0) return;
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string library = fixture.home + "/Library";
        const std::string caches = library + "/Caches";
        fixture.MakeDirectory(library);
        CHECK(chmod(library.c_str(), 0500) == 0);
        const EntrySnapshot libraryBefore = SnapshotEntry(library);
        const EntrySnapshot homeBefore = SnapshotEntry(fixture.home);

        const GuestCacheReport report =
            EnsureGuestCacheDirectory(fixture.home, true);
        CHECK(report.outcome == GuestCacheOutcome::Failed);
        CheckReportStage(report, "caches");
        CHECK(report.error == EACCES);
        CHECK(report.libraryExisted);
        CHECK(!report.cachesExisted);
        CHECK(!report.createdLibrary);
        CHECK(!report.createdCaches);
        CHECK(SameEntryMetadata(libraryBefore, SnapshotEntry(library)));
        CHECK(SameEntryMetadata(homeBefore, SnapshotEntry(fixture.home)));
        CHECK(!EntryExists(caches));
        CHECK(DirectoryEntries(library).empty());
    }
    {
        BundleLayoutFixture fixture;
        if(fixture.root.empty()) return;
        const std::string library = fixture.home + "/Library";
        CHECK(chmod(fixture.home.c_str(), 0500) == 0);
        const EntrySnapshot homeBefore = SnapshotEntry(fixture.home);

        const GuestCacheReport report =
            EnsureGuestCacheDirectory(fixture.home, true);
        CHECK(report.outcome == GuestCacheOutcome::Failed);
        CheckReportStage(report, "library");
        CHECK(report.error == EACCES);
        CHECK(!report.libraryExisted);
        CHECK(!report.cachesExisted);
        CHECK(!report.createdLibrary);
        CHECK(!report.createdCaches);
        CHECK(SameEntryMetadata(homeBefore, SnapshotEntry(fixture.home)));
        CHECK(!EntryExists(library));
        CHECK(DirectoryEntries(fixture.home).empty());
    }
}

} // anonymous namespace

int main() {
    TestConfiguredHomeDirectory();
    TestConfiguredHomeResolution();
    TestLegacyBundleLayout();
    TestLiveContainerRelativeBundleLayout();
    TestExecutableNamedBundleAlias();
    TestRelativeBundleComponents();
    TestManagedLegacyBundleLayout();
    TestEnvironmentSelection();
    TestEnvironmentFinalization();
    TestDyldPrintOptIn();
    TestArgumentCountsAndAlignment();
    TestLargeArgumentVector();
    TestLongAndEmptyStrings();
    TestStackExhaustion();
    TestGuestCacheInspectMissingLibrary();
    TestGuestCacheInspectMissingCaches();
    TestGuestCacheRepairCachesIdempotent();
    TestGuestCacheRepairCreatesLibraryAndCaches();
    TestGuestCachePreservesExistingCaches();
    TestGuestCacheEntryTypeRefusals();
    TestGuestCachePolicyGuards();
    TestGuestCacheRestrictiveUmask();
    TestGuestCacheReadOnlyDirectories();

    if(failures != 0) {
        std::cerr << failures << " guest bootstrap check(s) failed\n";
        return 1;
    }
    std::cout << "guest bootstrap host checks passed\n";
    return 0;
}
