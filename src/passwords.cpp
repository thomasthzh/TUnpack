#include "passwords.hpp"
#include "storage.hpp"
#include <wincrypt.h>
#include <shlobj.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace lu {
std::vector<std::wstring> splitLines(const std::wstring& text) {
    std::vector<std::wstring> out;
    size_t at=0;
    while(at<text.size()) {
        auto end=text.find(L'\n',at); if(end==std::wstring::npos) end=text.size();
        auto line=text.substr(at,end-at); if(!line.empty() && line.back()==L'\r') line.pop_back();
        if(!line.empty()) out.push_back(std::move(line));
        at=end+1;
    }
    return out;
}
static void secureWipe(void* ptr,size_t size) noexcept {
    if(!ptr||!size) return;
    volatile unsigned char* p=static_cast<volatile unsigned char*>(ptr);
    for(size_t i=0;i<size;++i) p[i]=0;
}
struct ScopedWipeString {
    std::string& value;
    explicit ScopedWipeString(std::string& s) noexcept : value(s) {}
    void wipeNow() noexcept { secureWipe(value.data(),value.size()); value.clear(); }
    ~ScopedWipeString() noexcept { wipeNow(); }
    ScopedWipeString(const ScopedWipeString&)=delete;
    ScopedWipeString& operator=(const ScopedWipeString&)=delete;
};
struct ScopedLocalFree {
    BYTE* ptr=nullptr;
    size_t wipeSize=0;
    ScopedLocalFree(BYTE* p,size_t wipe=0) noexcept : ptr(p), wipeSize(wipe) {}
    void releaseNow() noexcept {
        if(!ptr) return;
        if(wipeSize) secureWipe(ptr,wipeSize);
        LocalFree(ptr);
        ptr=nullptr;
        wipeSize=0;
    }
    ~ScopedLocalFree() noexcept { releaseNow(); }
    ScopedLocalFree(const ScopedLocalFree&)=delete;
    ScopedLocalFree& operator=(const ScopedLocalFree&)=delete;
};
using storage::put64;using storage::get64;using storage::putString;using storage::getString;
PasswordBook::PasswordBook(fs::path file) : file_(std::move(file)) {
    if(file_.empty())file_=storage::dataPath(L"passwords.dpapi");
    if(!fs::exists(file_)) return;
    std::ifstream input(file_,std::ios::binary);
    std::vector<char> encrypted((std::istreambuf_iterator<char>(input)),{});
    if(encrypted.size()>std::numeric_limits<DWORD>::max())
        throw std::runtime_error("Encrypted password database exceeds maximum supported size");
    DATA_BLOB source{DWORD(encrypted.size()),reinterpret_cast<BYTE*>(encrypted.data())}, clear{};
    if(!CryptUnprotectData(&source,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&clear))
        throw std::runtime_error("Cannot unlock password database with this Windows account");
    ScopedLocalFree clearGuard(clear.pbData,clear.cbData);
    std::string data(reinterpret_cast<char*>(clear.pbData),clear.cbData);
    ScopedWipeString dataGuard(data);
    clearGuard.releaseNow();
    size_t pos=0; auto count=get64(data,pos);
    for(uint64_t i=0;i<count;++i) {
        Password p; p.value=getString(data,pos); p.uses=get64(data,pos); p.last=get64(data,pos); p.directory=getString(data,pos);
        entries_.push_back(std::move(p));
    }
}
static std::string serializeEntries(const std::vector<Password>& entries) {
    std::string data; put64(data,entries.size());
    for(const auto& p:entries) { putString(data,p.value); put64(data,p.uses); put64(data,p.last); putString(data,p.directory); }
    return data;
}
void PasswordBook::persistEntries(const std::vector<Password>& entries) const {
    std::string plaintext=serializeEntries(entries);
    ScopedWipeString plaintextGuard(plaintext);
    if(plaintext.size()>std::numeric_limits<DWORD>::max())
        throw std::runtime_error("Password database exceeds maximum supported size");
    DATA_BLOB source{DWORD(plaintext.size()),reinterpret_cast<BYTE*>(plaintext.data())}, encrypted{};
    if(!CryptProtectData(&source,L"T解压密码本",nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&encrypted))
        throw std::runtime_error("Cannot save password database");
    ScopedLocalFree encryptedGuard(encrypted.pbData,0);
    plaintextGuard.wipeNow();
    std::string bytes(reinterpret_cast<char*>(encrypted.pbData),encrypted.cbData);
    encryptedGuard.releaseNow();
    storage::atomicWrite(file_,bytes);
}
size_t PasswordBook::count() const { std::scoped_lock lock(mutex_); return entries_.size(); }
std::vector<Password> PasswordBook::snapshot() const {std::scoped_lock lock(mutex_);return entries_;}
struct PasswordChanges {PasswordImport counts;std::vector<std::wstring> additions;};
static std::wstring readPasswordText(const fs::path& file,uint64_t limit,bool allowAcpFallback=false){
    auto size=fs::file_size(file);
    if(size>limit)throw std::runtime_error(utf8(limit==65536?L"自动密码提示超过 64 KiB":L"密码文本超过 16 MiB，请拆分后导入；不要将压缩分卷作为密码文本。"));
    std::ifstream input(file,std::ios::binary);if(!input)throw std::runtime_error("Cannot read password text file");
    std::string text(size_t(size),'\0');input.read(text.data(),std::streamsize(text.size()));
    if(input.gcount()!=std::streamsize(text.size())||input.peek()!=std::char_traits<char>::eof())throw std::runtime_error(utf8(L"文件未完整读取或正在变化，请稍后重新导入。"));
    if(text.starts_with("\xEF\xBB\xBF"))text.erase(0,3);
    if(std::any_of(text.begin(),text.end(),[](unsigned char c){return c<32&&c!='\r'&&c!='\n'&&c!='\t';}))throw std::runtime_error(utf8(L"文件含有二进制数据，请使用 UTF-8 密码文本。"));
    if(text.empty())return {};
    int length=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),int(text.size()),nullptr,0);
    if(length){
        std::wstring decoded(size_t(length),L'\0');
        MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,text.data(),int(text.size()),decoded.data(),length);
        return decoded;
    }
    if(allowAcpFallback){
        int acpLen=MultiByteToWideChar(936,MB_ERR_INVALID_CHARS,text.data(),int(text.size()),nullptr,0);
        if(acpLen){
            std::wstring decoded(size_t(acpLen),L'\0');
            MultiByteToWideChar(936,MB_ERR_INVALID_CHARS,text.data(),int(text.size()),decoded.data(),acpLen);
            bool hasCjk=std::any_of(decoded.begin(),decoded.end(),[](wchar_t c){return c>=0x4E00&&c<=0x9FFF;});
            if(hasCjk)return decoded;
        }
    }
    throw std::runtime_error(utf8(L"文件不是有效的 UTF-8 文本，请从原软件重新导出。"));
}
static std::wstring filenameHint(const fs::path& file){
    auto name=file.stem();
    auto digits=[](const std::wstring& text,size_t from){return text.size()>from&&std::all_of(text.begin()+from,text.end(),[](wchar_t c){return c>=L'0'&&c<=L'9';});};
    bool rar=lower(file.extension().wstring())==L".rar";
    for(unsigned i=0;i<8;++i){auto extension=lower(name.extension().wstring());
        if(archiveExtension(name)&&extension!=L".001"){rar|=extension==L".rar";name=name.stem();}
        else if((extension.size()==4&&digits(extension,1)&&archiveExtension(name.stem()))||(rar&&extension.size()<=11&&extension.starts_with(L".part")&&digits(extension,5))||(extension.size()==4&&extension[1]>=L'r'&&extension[1]<=L'z'&&digits(extension,2)))name=name.stem();
        else break;
    }return name.wstring();
}
static PasswordChanges classify(const std::vector<Password>& entries,const std::vector<std::wstring>& values){
    PasswordChanges changes;std::unordered_set<std::wstring> existing;existing.reserve(entries.size()+values.size());for(const auto& p:entries)existing.insert(p.value);
    for(const auto& value:values)if(!value.empty()){if(existing.insert(value).second){changes.additions.push_back(value);++changes.counts.added;}else ++changes.counts.duplicates;}
    return changes;
}
PasswordImport PasswordBook::preview(const std::vector<std::wstring>& values) const {std::scoped_lock lock(mutex_);return classify(entries_,values).counts;}
static void extractHints(const std::wstring& text,const std::function<void(const std::wstring&)>& append) {
    static const wchar_t* const keywords[]={L"解压密码",L"密码",L"解压码",L"提取码",L"密钥",L"口令",L"password",L"passwd",L"pwd",L"pass",L"pw",L"key"};
    auto isSep=[](wchar_t c){return iswspace(c)||c==L':'||c==L'：'||c==L'='||c==L'.'||c==L'_'||c==L'-';};
    auto isStop=[](wchar_t c){return iswspace(c)||c==L'['||c==L']'||c==L'【'||c==L'】'||c==L'('||c==L')'||c==L'（'||c==L'）'||c==L','||c==L'，'||c==L';'||c==L'；';};
    for(size_t i=0;i<text.size();){
        size_t matched=0;
        for(const wchar_t* kw:keywords){
            size_t len=0;while(kw[len])++len;
            if(i+len>text.size())continue;
            bool ok=true;
            for(size_t j=0;j<len;++j){if(towlower(text[i+j])!=kw[j]){ok=false;break;}}
            if(ok){matched=len;break;}
        }
        if(!matched){++i;continue;}
        size_t p=i+matched;
        while(p<text.size()&&isSep(text[p]))++p;
        size_t start=p;
        while(p<text.size()&&!isStop(text[p]))++p;
        if(p>start){append(text.substr(start,p-start));i=p;}
        else i+=matched;
    }
}
PasswordImport PasswordBook::add(const std::vector<std::wstring>& values) {
    std::scoped_lock saveLock(saveMutex_);
    std::vector<Password> nextEntries;
    {
        std::scoped_lock lock(mutex_);
        nextEntries=entries_;
    }
    auto changes=classify(nextEntries,values);
    if(!changes.counts.added) return changes.counts;
    nextEntries.reserve(nextEntries.size()+changes.additions.size());
    for(const auto& value:changes.additions) nextEntries.push_back({value,0,0,{}});
    persistEntries(nextEntries);
    {
        std::scoped_lock lock(mutex_);
        entries_=std::move(nextEntries);
    }
    return changes.counts;
}
void PasswordBook::success(const std::wstring& value,const fs::path& file) {
    if(value.empty()) return;
    auto directory=lower(fs::absolute(file).parent_path().wstring());
    auto now=uint64_t(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
    std::scoped_lock saveLock(saveMutex_);
    std::vector<Password> nextEntries;
    {
        std::scoped_lock lock(mutex_);
        nextEntries=entries_;
    }
    auto it=std::find_if(nextEntries.begin(),nextEntries.end(),[&](const auto& p){return p.value==value;});
    if(it==nextEntries.end()) {nextEntries.push_back({value,0,0,{}});it=nextEntries.end()-1;}
    ++it->uses; it->last=now;
    it->directory=std::move(directory);
    persistEntries(nextEntries);
    {
        std::scoped_lock lock(mutex_);
        entries_=std::move(nextEntries);
    }
}
std::vector<std::wstring> PasswordBook::directoryHints(const fs::path& file) const {
    static constexpr std::array<const wchar_t*,5> kHintNames={L"password.txt",L"密码.txt",L"解压密码.txt",L"说明.txt",L"readme.txt"};
    static constexpr size_t kMaxHintCacheEntries=64;
    const auto parentDir=file.parent_path();
    const auto dirKey=fs::absolute(file).parent_path().lexically_normal().wstring();
    auto collectMeta=[&]{
        std::array<HintFileMeta,5> out{};
        for(size_t i=0;i<kHintNames.size();++i){
            const auto p=parentDir/kHintNames[i];
            std::error_code error;
            if(!fs::is_regular_file(p,error)||error) continue;
            out[i].exists=true;
            out[i].size=fs::file_size(p,error);
            if(error){out[i]={};continue;}
            out[i].writeTime=fs::last_write_time(p,error);
            if(error){out[i]={};continue;}
        }
        return out;
    };
    const auto meta=collectMeta();
    {
        std::scoped_lock lock(hintCacheMutex_);
        if(auto it=hintCache_.find(dirKey);it!=hintCache_.end()&&it->second.files==meta){
            it->second.lastUsed=++hintCacheClock_;
            hintCacheHits_.fetch_add(1,std::memory_order_relaxed);
            return it->second.hints;
        }
    }
    std::vector<std::wstring> dirHints;
    std::unordered_set<std::wstring> seen;
    auto append=[&](const std::wstring& value){if(!value.empty()&&seen.insert(value).second)dirHints.push_back(value);};
    bool cacheable=true;
    for(size_t i=0;i<kHintNames.size();++i){
        if(!meta[i].exists) continue;
        std::wstring n(kHintNames[i]);
        bool isNote=(n==L"说明.txt"||n==L"readme.txt");
        bool rawLines=!isNote;
        bool allowAcp=isNote||n==L"解压密码.txt";
        try{
            hintFileReads_.fetch_add(1,std::memory_order_relaxed);
            auto w=readPasswordText(parentDir/kHintNames[i],65536,allowAcp);
            extractHints(w,append);
            if(rawLines)for(const auto& line:splitLines(w))append(line);
        }catch(const std::exception&){
            cacheable=false;
            /* Optional local hints must not block the archive. */
        }
    }
    if(cacheable&&collectMeta()==meta){
        std::scoped_lock lock(hintCacheMutex_);
        if(hintCache_.size()>=kMaxHintCacheEntries&&!hintCache_.contains(dirKey)){
            auto oldest=std::min_element(hintCache_.begin(),hintCache_.end(),[](const auto& a,const auto& b){
                return a.second.lastUsed<b.second.lastUsed;
            });
            if(oldest!=hintCache_.end()) hintCache_.erase(oldest);
        }
        hintCache_[dirKey]=DirectoryHintCache{meta,dirHints,++hintCacheClock_};
    }
    return dirHints;
}
std::vector<std::wstring> PasswordBook::ranked(const fs::path& file,const std::wstring& preferred) const {
    rankedCalls_.fetch_add(1,std::memory_order_relaxed);
    std::vector<std::wstring> out;std::unordered_set<std::wstring> seen;
    auto append=[&](const std::wstring& value){if(!value.empty()&&seen.insert(value).second)out.push_back(value);};
    append(preferred);
    extractHints(filenameHint(file),append);extractHints(file.stem().wstring(),append);
    if(file.has_parent_path()){
        auto parentName=file.parent_path().filename().wstring();
        if(parentName.find(L"密码")!=std::wstring::npos||parentName.find(L"解压码")!=std::wstring::npos||parentName.find(L"提取码")!=std::wstring::npos)
            extractHints(parentName,append);
    }
    for(const auto& h:directoryHints(file)) append(h);
    auto items=snapshot();
    auto directory=lower(fs::absolute(file).parent_path().wstring());
    std::stable_sort(items.begin(),items.end(),[&](const auto& a,const auto& b){
        if((a.directory==directory)!=(b.directory==directory)) return a.directory==directory;
        if(a.last!=b.last) return a.last>b.last;
        return a.uses>b.uses;
    });
    for(const auto& p:items) append(p.value);
    out.insert(out.begin(),L"");
    return out;
}
PasswordImport PasswordBook::importText(const fs::path& file) {
    return add(splitLines(readPasswordText(file,16*1024*1024)));
}
PasswordImportBatch PasswordBook::importTexts(const std::vector<fs::path>& files){
    PasswordImportBatch batch;
    for(const auto& file:files){try{auto result=importText(file);batch.totals.added+=result.added;batch.totals.duplicates+=result.duplicates;++batch.files;}
        catch(const std::exception& error){batch.failures.push_back({file,wide(error.what())});}}
    return batch;
}
}
