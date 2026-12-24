#include "git_sources.hpp"
#include "package.hpp"
#include "lang/child_process.hpp"
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <algorithm>
#include <charconv>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lang {
namespace {
namespace fs=std::filesystem;
constexpr std::string_view magic="new-lang-sources 1\n";
[[noreturn]] void fail(std::string message) { throw Diagnostic("E_FETCH",std::move(message)); }

void validate_https(std::string_view url) {
    auto slash=url.find('/',8);
    if (!url.starts_with("https://") || slash==url.npos || slash==8 ||
        url.find_first_of("@?#\\")!=url.npos ||
        std::any_of(url.begin(),url.end(),[](unsigned char c){ return c<=32 || c==127; }))
        fail("expected an HTTPS repository URL without credentials or query");
}

struct Repository {
    std::string ca_file,helper;
    fs::path directory;
    std::string git;
    explicit Repository() {
        auto executable=llvm::sys::findProgramByName("git");
        if (!executable) fail("Git executable not found");
        git=*executable;
        llvm::SmallString<256> temp;
        if (auto ec=llvm::sys::fs::createUniqueDirectory("new-lang-fetch",temp))
            fail("cannot create temporary repository: "+ec.message());
        directory=temp.str().str();
    }
    Repository(const Repository&)=delete;
    ~Repository() {
        std::error_code ec;
        fs::remove_all(directory,ec);
    }

    void run(std::initializer_list<std::string> command,std::string_view input={},
             const child_process::OutputSink& output={}) const {
        std::vector<std::string> args{"-i","PATH=/usr/bin:/bin","GIT_CONFIG_NOSYSTEM=1","GIT_CONFIG_GLOBAL=/dev/null",
            "GIT_TERMINAL_PROMPT=0","GIT_ALLOW_PROTOCOL=https:file","LC_ALL=C",git,"-C",directory.string(),
            "-c","core.hooksPath=/dev/null","-c","http.followRedirects=false","-c","gc.auto=0"};
        if (*command.begin()=="fetch") {
            if (!ca_file.empty()) args.insert(args.end(),{"-c","http.sslCAInfo="+ca_file});
            if (!helper.empty()) {
                args.insert(args.begin()+1,"NEW_LANG_GIT_HELPER="+helper);
                // Git appends the operation to this fixed command. Only request credentials.
                args.insert(args.end(),{"-c","credential.useHttpPath=true","-c",
                    R"(credential.helper=!f() { if test "$1" = get; then exec "$NEW_LANG_GIT_HELPER" get; fi; }; f)"});
            }
        }
        args.insert(args.end(),command);
        auto result=child_process::stream({"/usr/bin/env",args.data(),args.size(),
            [](const void* input,std::size_t i)->std::string_view {return static_cast<const std::string*>(input)[i];}},input,output);
        if (result.status!=NEW_LANG_CHILD_OK || result.signaled || result.detail)
            fail("Git "+*command.begin()+" failed while reading pinned package (check the URL, commit, TLS trust, credentials and Git installation)");
    }
};

bool source_name(std::string_view file) {
    if (file=="package.nlpkg") return true;
    if (!file.ends_with(".lang")) return false;
    file.remove_suffix(5);
    bool first=true;
    for (char c:file) {
        if (c=='/' && !first) {first=true;continue;}
        if (c!='_' && !(c>='a' && c<='z') && !(c>='A' && c<='Z') && (first || c<'0' || c>'9')) return false;
        first=false;
    }
    return !first;
}

std::string_view take(std::string_view& text,char delimiter) {
    auto end=text.find(delimiter);
    if (end==text.npos) fail("truncated source record");
    auto field=text.substr(0,end);
    text.remove_prefix(end+1);
    return field;
}

std::uint64_t length(std::string_view text) {
    std::uint64_t n{};
    auto [end,error]=std::from_chars(text.data(),text.data()+text.size(),n);
    if (error!=std::errc{} || end!=text.data()+text.size()) fail("invalid source record length");
    return n;
}

std::uint64_t position(std::FILE* file) {
    auto offset=::ftello(file);
    if (offset<0) fail("cannot locate Git source data");
    return offset;
}
}

GitSources::Files GitSources::download(const std::string& url,const std::string& commit,bool index) {
    Repository repo;
    if (url.starts_with("https://")) {
        repo.ca_file=options_.ca_file;
        if (auto it=options_.helpers.find(url);it!=options_.helpers.end()) repo.helper=it->second;
    }
    repo.run({"init","--quiet","--bare","--template=","--object-format="+std::string(commit.size()==40?"sha1":"sha256"),"."});
    repo.run({"fetch","--quiet","--no-tags","--no-recurse-submodules","--depth=1","--",url,commit});
    std::string expected=commit+"\n";
    std::string_view remaining=expected;
    repo.run({"rev-parse","--verify","FETCH_HEAD^{commit}"},{},[&](std::string_view bytes) {
        if (!remaining.starts_with(bytes)) fail("the fetched revision is not the requested commit");
        remaining.remove_prefix(bytes.size());
    });
    if (!remaining.empty()) fail("the fetched revision is not the requested commit");

    // Keep only the names and object IDs needed for the batch request.
    std::string query,partial;
    std::map<std::string,std::vector<std::string>> objects;
    auto entry=[&](std::string_view record) {
        auto meta=take(record,'\t');
        if (index?record!="registry.nlindex":!source_name(record)) return;
        auto mode=take(meta,' ');
        if ((mode!="100644" && mode!="100755") || take(meta,' ')!="blob")
            fail("package sources must be ordinary Git files");
        objects[std::string(meta)].emplace_back(record);
    };
    repo.run({"ls-tree","-rz",commit},{},[&](std::string_view bytes) {
        while (!bytes.empty()) {
            auto end=bytes.find('\0');
            partial+=bytes.substr(0,end);
            if (end==bytes.npos) return;
            entry(partial);
            partial.clear();
            bytes.remove_prefix(end+1);
        }
    });
    if (!partial.empty()) fail("truncated Git tree");
    if (objects.empty()) fail("Git package contains no source files");
    // A tree can name one blob many times. Ask Git for it once and
    // share its offset across paths until the v1 store is published.
    for (const auto& [id,_]:objects) query+=id+"\n";

    // One private, automatically removed spool per graph. Its descriptor
    // stays open across candidates, independently of the temporary repos.
    if (!scratch_) {
        auto* temp=std::tmpfile();
        if (!temp) fail("cannot create temporary Git source storage");
        scratch_.reset(temp,&std::fclose);
    }
    Files sources;
    auto next=objects.begin();
    std::optional<Blob> active;
    std::uint64_t left=0;
    llvm::SHA256 hash;
    repo.run({"cat-file","--batch"},query,[&](std::string_view bytes) {
        while (!bytes.empty()) {
            if (!active) {
                if (next==objects.end()) fail("unexpected Git source data");
                auto end=bytes.find('\n');
                partial+=bytes.substr(0,end);
                if (end==bytes.npos) return;
                bytes.remove_prefix(end+1);
                std::string_view header=partial;
                if (take(header,' ')!=next->first || take(header,' ')!="blob")
                    fail("unexpected Git source blob");
                active=Blob{true,position(scratch_.get()),length(header),{}};
                left=active->size;
                partial.clear();
                hash.init();
            }
            auto count=std::min<std::uint64_t>(left,bytes.size());
            if (count) {
                if (std::fwrite(bytes.data(),1,count,scratch_.get())!=count)
                    fail("cannot write temporary Git source storage");
                hash.update(llvm::StringRef(bytes.data(),count));
                left-=count;
                bytes.remove_prefix(count);
            }
            if (bytes.empty()) return;
            if (bytes.front()!='\n') fail("invalid Git source terminator");
            bytes.remove_prefix(1);
            active->digest=hash.final();
            for (auto& name:next->second)
                if (!sources.emplace(std::move(name),*active).second) fail("duplicate Git source");
            ++next;
            active.reset();
        }
    });
    if (active || next!=objects.end()) fail("truncated Git source data");
    if (std::fflush(scratch_.get())) fail("cannot flush temporary Git source storage");
    return sources;
}

void GitSources::configure(std::string path,bool fetch,GitFetchOptions options) {
    std::error_code ec;
    if (!options.ca_file.empty()) {
        auto pem=fs::canonical(options.ca_file,ec);
        if (ec || !fs::is_regular_file(pem,ec)) fail("expected a CA certificate file");
        options.ca_file=pem.string();
    }
    for (const auto& [url,helper]:options.helpers) {
        validate_https(url);
        if (!fs::path(helper).is_absolute() || !fs::is_regular_file(helper,ec) ||
            !llvm::sys::fs::can_execute(helper))
            fail("credential helper must be an absolute path to an executable file");
    }
    options_=std::move(options);
    path_=std::move(path);
    fetch_=fetch;
}

void GitSources::insert(const std::string& id,Files files) {
    if (files.contains("registry.nlindex")) {
        if (files.size()!=1) fail("expected a single registry index");
    } else if (!files.contains("package.nlpkg")) fail("Git repository must contain package.nlpkg at its root");
    if (!packages_.emplace(id,std::move(files)).second) fail("duplicate Git package");
}

void GitSources::load() {
    if (loaded_) return;
    loaded_=true;
    if (path_.empty()) return;
    int fd=::open(path_.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd<0 && errno==ENOENT) return;
    struct stat status{};
    auto* file=fd>=0 && !::fstat(fd,&status) && S_ISREG(status.st_mode)?::fdopen(fd,"rb"):nullptr;
    if (!file) {
        if (fd>=0) ::close(fd);
        fail("expected a regular source store at '"+path_+"'");
    }
    store_.reset(file,&std::fclose);
    // Verify the exact v1 byte stream as it is indexed. No allocation
    // depends on a declared payload length before the data has been read.
    llvm::SHA256 hash;
    struct Line {
        char* text{};
        std::size_t capacity{};
        ~Line() { std::free(text); }
    } line;
    auto next=[&](bool payload=true) -> std::string_view {
        auto n=::getline(&line.text,&line.capacity,file);
        if (n<=0 || line.text[n-1]!='\n') fail("truncated source record");
        if (payload) hash.update(llvm::StringRef(line.text,n));
        return {line.text,static_cast<std::size_t>(n-1)};
    };
    if (next(false)!=magic.substr(0,magic.size()-1)) fail("unrecognized source store '"+path_+"'");
    std::string expected(next(false));
    while (position(file)<static_cast<std::uint64_t>(status.st_size)) {
        auto id=std::string(next());
        if (id.size()!=64 || id.find_first_not_of("0123456789ABCDEF")!=id.npos) fail("invalid Git package key");
        Files files;
        for (;;) {
            auto record=next();
            if (record.empty()) break;
            auto name=take(record,' ');
            if (!source_name(name) && name!="registry.nlindex") fail("invalid Git package file");
            Blob blob{false,position(file),length(record),{}};
            llvm::SHA256 content;
            char buffer[65536];
            for (auto left=blob.size;left;) {
                auto count=std::min<std::uint64_t>(left,sizeof buffer);
                if (std::fread(buffer,1,count,file)!=count) fail("truncated source record");
                hash.update(llvm::StringRef(buffer,count));
                content.update(llvm::StringRef(buffer,count));
                left-=count;
            }
            if (std::fgetc(file)!='\n') fail("invalid source record length");
            hash.update("\n");
            blob.digest=content.final();
            if (!files.emplace(name,blob).second) fail("duplicate Git package file");
        }
        insert(id,std::move(files));
        original_.insert(id);
    }
    if (std::fgetc(file)!=EOF || std::ferror(file) || llvm::toHex(hash.final())!=expected)
        fail("damaged source store '"+path_+"'");
}

std::optional<std::string> GitSources::previous_index(const std::string& current) const {
    for (const auto& [key,files]:packages_) {
        if (key==current) continue;
        auto found=files.find("registry.nlindex");
        if (found!=files.end()) return source(key,found->first);
    }
    return {};
}

bool GitSources::available(const std::string& spec) const {
    return fetch_ || packages_.contains(PackageGraph::digest(spec));
}

void GitSources::validate(const std::string& spec,bool transitive) {
    if (!spec.starts_with("git+")) fail("expected a pinned Git source");
    const auto hash=spec.find('#');
    if (hash==spec.npos) fail("Git dependency needs a full commit after #");
    auto url=spec.substr(4,hash-4),commit=spec.substr(hash+1);
    if ((commit.size()!=40 && commit.size()!=64) || commit.find_first_not_of("0123456789abcdef")!=commit.npos)
        fail("Git dependency requires a full lowercase commit ID");
    if (url.starts_with("https://")) {
        validate_https(url);
    } else if (!url.starts_with("file:///") || transitive) {
        fail("Git dependencies require HTTPS (local file URLs are only accepted from local manifests)");
    }
}

std::string GitSources::acquire(const std::string& spec,bool transitive,bool index) {
    validate(spec,transitive);
    const auto hash=spec.find('#');
    load();
    const auto id=PackageGraph::digest(index?"registry:"+spec:spec);
    if (!packages_.contains(id)) {
        auto url=spec.substr(4,hash-4),commit=spec.substr(hash+1);
        if (!fetch_) fail("missing Git snapshot for "+commit+"; run new-lang fetch <manifest>");
        insert(id,download(url,commit,index));
    }
    if (contains(id,"registry.nlindex")!=index) fail("incorrect Git snapshot kind");
    return id;
}

void GitSources::read(const Blob& blob,const std::function<void(std::string_view)>& consume) const {
    const auto fd=::fileno((blob.downloaded?scratch_:store_).get());
    char buffer[65536];
    llvm::SHA256 content;
    for (std::uint64_t at=0;at<blob.size;) {
        auto count=std::min<std::uint64_t>(blob.size-at,sizeof buffer);
        auto n=::pread(fd,buffer,count,blob.offset+at);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) fail("cannot read indexed Git source");
        content.update(llvm::StringRef(buffer,n));
        consume({buffer,static_cast<std::size_t>(n)});
        at+=n;
    }
    if (content.final()!=blob.digest) fail("Git source changed while reading");
}

std::string GitSources::source(const std::string& id,const std::string& file) const {
    const auto& files=packages_.at(id);
    auto it=files.find(file);
    if (it==files.end()) throw Diagnostic("E_IMPORT","missing module file '"+file+"' in Git package");
    std::string text;
    if (it->second.size>text.max_size()) fail("Git source cannot fit in a string");
    text.reserve(it->second.size);
    read(it->second,[&](std::string_view chunk){text+=chunk;});
    return text;
}

bool GitSources::contains(const std::string& id,const std::string& file) const {
    return packages_.at(id).contains(file);
}

bool GitSources::publish(const std::set<std::string>& selected) {
    load();
    if (selected==original_) return false;
    write_package_file(path_,[&](llvm::raw_fd_ostream& out) {
        // Reserve the fixed-width v1 checksum and fill it only after
        // all selected records have been read and verified.
        out<<magic<<std::string(64,'0')<<'\n';
        llvm::SHA256 hash;
        auto emit=[&](std::string_view bytes) {
            hash.update(llvm::StringRef(bytes));
            out<<bytes;
            if (out.has_error()) fail("cannot write Git source store");
        };
        for (const auto& id:selected) {
            emit(id+"\n");
            for (const auto& [file,blob]:packages_.at(id)) {
                emit(file+" "+std::to_string(blob.size)+"\n");
                read(blob,emit);
                emit("\n");
            }
            emit("\n");
        }
        out.flush();
        if (out.has_error()) fail("cannot flush Git source store");
        auto digest=llvm::toHex(hash.final());
        out.pwrite(digest.data(),digest.size(),magic.size());
    });
    return true;
}
}
