#include "core.hpp"
#include "password_probe.hpp"
#include <bit7z/bitarchivereader.hpp>
#include <bit7z/bitfilecompressor.hpp>
#include <bit7z/biterror.hpp>
#include <shobjidl.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwctype>
#include <exception>
#include <fstream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace lu {
using namespace bit7z;
bool isCancelled(const std::exception& error){if(dynamic_cast<const Cancelled*>(&error))return true;if(auto engine=dynamic_cast<const BitException*>(&error))return engine->nativeCode()==E_ABORT;return std::string(error.what())=="Cancelled";}
std::wstring errorText(const std::exception& error){
    std::string message=error.what();
    if(message=="Cancelled")return L"已取消，未开始清理原包";
    if(message.starts_with("Cannot open archive:"))return L"未能打开：密码未匹配、分卷不完整，或文件损坏。改名的分卷请用“手工分卷”指定顺序。";
    if(message.starts_with("Missing first"))return L"找不到首卷，请补齐首卷，或用“手工分卷”按顺序加入全部文件。";
    if(message.starts_with("Missing RAR volume"))return L"RAR 分卷中间有缺卷，请补齐后再解压。";
    if(message.starts_with("Missing ZIP volume"))return L"ZIP 分卷不完整，请补齐 "+wide(message.substr(19))+L"；请将 .z01 起的各卷与末卷 .zip 放在同一目录或相邻目录，原文件保留。";
    if(message.starts_with("Missing middle volume"))return L"分卷不连续，请补齐缺失卷，或用“手工分卷”确认文件和顺序。";
    if(message.starts_with("Ambiguous RAR volumes"))return L"同一卷号存在多个 RAR 文件，请用“手工分卷”确认文件和顺序。";
    if(message.starts_with("Ambiguous split volume"))return L"找到多个可能的分卷，请用“手工分卷”确认顺序；原文件保留。";
    if(message.starts_with("Selected file is outside"))return L"所选文件不属于这个压缩包的有效分卷范围，请单独确认文件；原文件保留。";
    if(message.starts_with("This is a normal document"))return L"这是正常文档或应用容器。若需要拆开它，请右键选择“明确按压缩容器解压”。";
    if(message.starts_with("Archive contains an absolute")||message.starts_with("Archive output path"))return L"包内存在越界路径，已停止解压并保留原包。";
    if(message.starts_with("Archive contains duplicate"))return L"包内存在重名文件（包括大小写冲突），已停止并保留原包。";
    if(message.starts_with("Archive contains a link"))return L"包内包含文件链接，已停止自动解压并保留原包。";
    if(message.starts_with("Cannot confirm all participating"))return L"已解压，但无法确认完整分卷列表；全部原包已保留。";
    if(message.starts_with("Cannot read input")||message.starts_with("Cannot map input"))return L"无法读取文件，请检查文件是否存在或被其他程序占用。";
    if(message.starts_with("Cannot write restored")||message.starts_with("Cannot finish restored"))return L"无法写入还原结果，请检查磁盘空间和输出目录权限。";
    if(message.starts_with("Nested archive depth"))return L"嵌套层数超过 32，剩余压缩包和全部原包已保留。";
    if(message.starts_with("Cannot unlock password"))return L"当前 Windows 账户无法解密这个密码本。请使用原账户，或重新导入密码文本。";
    if(auto engine=dynamic_cast<const BitException*>(&error)){
        if(engine->code()==BitError::InvalidZipPassword)return L"创建加密 ZIP 需要 ASCII 密码。中文密码请创建 7z 压缩包。";
        if(engine->code()==BitFailureSource::WrongPassword)return L"密码未匹配，原包已保留。";
        if(engine->code()==BitFailureSource::CRCError||engine->code()==BitFailureSource::DataError)return L"压缩数据校验失败，文件可能损坏或密码不匹配；原包已保留。";
        if(engine->nativeCode()==E_ABORT)return L"操作已停止，原包保留。";
        return L"解压引擎操作失败，请检查文件完整性、磁盘空间与目录权限（"+wide(engine->code().category().name())+L" "+std::to_wstring(engine->code().value())+L"）。";
    }
    return wide(message);
}
static const BitInFormat Lz4{0x0f},Lz5{0x10},Lizard{0x11};
static bool parseDigits(const std::wstring& s,size_t from,size_t to,unsigned long long& value){
    if(from>=to||to>s.size())return false;
    unsigned long long acc=0;
    for(size_t i=from;i<to;++i){
        if(s[i]<L'0'||s[i]>L'9')return false;
        if(acc>(UINT64_MAX-9)/10)return false;
        acc=acc*10+unsigned(s[i]-L'0');
    }
    value=acc;
    return true;
}
static std::optional<size_t> parseManualRarVolumeIndex(const std::wstring& rawName){
    auto name=lower(rawName);
    if(name.starts_with(L"archive.part")&&name.ends_with(L".rar")&&name.size()>16){
        unsigned long long number=0;
        if(parseDigits(name,12,name.size()-4,number)&&number>0)return size_t(number-1);
        return {};
    }
    size_t extPos=0;
    if(name.starts_with(L"archive.part1."))extPos=14;
    else if(name.starts_with(L"archive."))extPos=8;
    else return {};
    if(name.size()==extPos+3&&name[extPos]>=L'r'&&name[extPos]<=L'z'){
        unsigned long long num=0;
        if(parseDigits(name,extPos+1,extPos+3,num))return size_t(name[extPos]-L'r')*100+size_t(num)+1;
    }
    return {};
}
static std::optional<unsigned long long> parseZipVolumeNumber(const std::wstring& rawName){
    auto name=lower(rawName);
    if(!name.starts_with(L"archive.z")||name.size()<=9)return {};
    unsigned long long number=0;
    if(!parseDigits(name,9,name.size(),number))return {};
    return number;
}
struct Opened {
    Bit7zLibrary& library;
    Input source;
    InputBuffer buffer;
    std::istream stream;
    std::wstring enginePassword;
    std::unique_ptr<BitArchiveReader> reader;
    bool manualRar=false;
    std::shared_ptr<std::vector<fs::path>> usedVolumes=std::make_shared<std::vector<fs::path>>();
    explicit Opened(Bit7zLibrary& lib,Input in,const std::wstring& password)
        :library(lib),source(std::move(in)),buffer(source),stream(&buffer),enginePassword(password) {
        library.setVolumeResolver({});
        usedVolumes->push_back(source.path);
        library.setVolumeObserver([used=usedVolumes](const std::wstring& path){fs::path p(path);if(std::find(used->begin(),used->end(),p)==used->end())used->push_back(p);});
        const auto kind=signature(source);
        const BitInFormat& format=source.formatHint==L"zip"?BitFormat::Zip:source.formatHint==L"7z"?BitFormat::SevenZip:kind==L"lz4"?Lz4:kind==L"lz5"?Lz5:kind==L"liz"?Lizard:BitFormat::Auto;
        manualRar=source.files.size()>1&&kind==L"rar"&&std::all_of(source.files.begin(),source.files.end(),[](const auto& file){return file->size>=6&&!std::memcmp(file->data,"Rar!\x1a\x07",6);});
        if(manualRar){
            auto paths=source.paths();
            library.setVolumeResolver([paths](const std::wstring& name)->std::wstring{
                size_t index=0;
                if(!name.empty()){
                    auto parsed=parseManualRarVolumeIndex(name);
                    if(!parsed||*parsed>=paths.size())return{};
                    index=*parsed;
                }
                return paths[index].wstring();
            },L"archive.part1.rar");
        }
        if(source.nativeVolumes){
            auto paths=source.paths();
            library.setVolumeResolver([paths](const std::wstring& name)->std::wstring{
                if(name.empty()||lower(name)==L"archive.zip")return paths.back().wstring();
                auto number=parseZipVolumeNumber(name);
                return number&&*number&&*number<paths.size()?paths[size_t(*number-1)].wstring():std::wstring{};
            },L"archive.zip");
        }
        try {
            if(source.canUseNative()||manualRar)reader=std::make_unique<BitArchiveReader>(lib,source.path.wstring(),format,password);
            else reader=std::make_unique<BitArchiveReader>(lib,stream,format,password);
        }catch(...){library.setVolumeResolver({});library.setVolumeObserver({});throw;}
    }
    ~Opened(){reader.reset();library.setVolumeResolver({});library.setVolumeObserver({});}
};
static std::wstring formatName(const BitInFormat& f) {
    if(f==Lz4)return L"lz4";
    if(f==Lz5)return L"lz5";
    if(f==Lizard)return L"liz";
    if(f==BitFormat::SevenZip) return L"7z";
    if(f==BitFormat::Zip) return L"zip";
    if(f==BitFormat::Rar || f==BitFormat::Rar5) return L"rar";
    if(f==BitFormat::GZip) return L"gz";
    if(f==BitFormat::BZip2) return L"bz2";
    if(f==BitFormat::Xz) return L"xz";
    if(f==BitFormat::Zstd) return L"zst";
    if(f==BitFormat::Tar) return L"tar";
    if(f==BitFormat::Iso) return L"iso";
    if(f==BitFormat::Cab) return L"cab";
    if(f==BitFormat::Wim) return L"wim";
    if(f==BitFormat::Lzma) return L"lzma";
    if(f==BitFormat::Arj) return L"arj";
    if(f==BitFormat::Lzh) return L"lzh";
    if(f==BitFormat::Cpio) return L"cpio";
    if(f==BitFormat::Deb) return L"deb";
    if(f==BitFormat::Rpm) return L"rpm";
    if(f==BitFormat::Udf) return L"udf";
    if(f==BitFormat::Dmg) return L"dmg";
    if(f==BitFormat::Xar) return L"xar";
    return {};
}
static bool documentContainer(const BitArchiveReader& reader) {
    if(reader.detectedFormat()!=BitFormat::Zip) return false;
    bool content=false,office=false,apk=false,epub=false,jar=false;
    for(uint32_t i=0;i<reader.itemsCount();++i) {
        auto p=lower(reader.itemProperty(i,BitProperty::Path).getString());
        std::replace(p.begin(),p.end(),L'\\',L'/');
        content|=p==L"[content_types].xml";
        office|=p.starts_with(L"word/")||p.starts_with(L"xl/")||p.starts_with(L"ppt/");
        apk|=p==L"androidmanifest.xml";
        epub|=p==L"meta-inf/container.xml";
        jar|=p==L"meta-inf/manifest.mf";
    }
    return (content && office)||apk||epub||jar;
}
static void setCallbacks(BitAbstractArchiveHandler& reader,const Progress& progress,const std::wstring& phase) {
    if(progress&&!progress(phase,0,0,ProgressUnit::Bytes))throw Cancelled();
    auto total=std::make_shared<uint64_t>(0);
    reader.setTotalCallback([total](uint64_t n){*total=n;});
    reader.setProgressCallback([progress,total,phase](uint64_t n){return !progress||progress(phase,n,*total,ProgressUnit::Bytes);});
}
static uint64_t propertyUInt(const BitPropVariant& v) {
    if(v.isUInt64()) return v.getUInt64();
    if(v.isUInt32()) return v.getUInt32();
    if(v.isUInt16()) return v.getUInt16();
    return 0;
}
struct MagicExpectation {
    size_t offset=0;
    const char* bytes=nullptr;
    size_t len=0;
};
static std::optional<MagicExpectation> expectedMagicForPath(const std::wstring& rawPath){
    auto p=lower(rawPath);
    auto dot=p.rfind(L'.');
    std::wstring ext=(dot!=std::wstring::npos)?p.substr(dot):L"";
    // Handle anti-ban CJK noise inside .7z.删除文字001 / .7z.001
    if(p.find(L".7z.")!=std::wstring::npos&&ext.find(L"001")!=std::wstring::npos)return MagicExpectation{0,"7z\xBC\xAF\x27\x1C",6};
    if(ext==L".7z")return MagicExpectation{0,"7z\xBC\xAF\x27\x1C",6};
    if(ext==L".zip"||ext==L".zipx")return MagicExpectation{0,"PK\x03\x04",4};
    if(ext==L".rar")return MagicExpectation{0,"Rar!\x1A\x07",6};
    if(ext==L".png")return MagicExpectation{0,"\x89PNG\r\n\x1A\n",8};
    if(ext==L".jpg"||ext==L".jpeg")return MagicExpectation{0,"\xFF\xD8\xFF",3};
    if(ext==L".pdf")return MagicExpectation{0,"%PDF-",5};
    if(ext==L".mp4"||ext==L".mov"||ext==L".m4v")return MagicExpectation{4,"ftyp",4};
    if(ext==L".gz"||ext==L".tgz")return MagicExpectation{0,"\x1F\x8B",2};
    if(ext==L".zst")return MagicExpectation{0,"\x28\xB5\x2F\xFD",4};
    if(ext==L".xz"||ext==L".txz")return MagicExpectation{0,"\xFD""7zXZ\0",6};
    if(ext==L".bz2"||ext==L".tbz2")return MagicExpectation{0,"BZh",3};
    if(ext==L".exe"||ext==L".dll")return MagicExpectation{0,"MZ",2};
    return {};
}
class PrefixCaptureBuf final : public std::streambuf {
public:
    unsigned char buf[64]{};
    size_t captured=0;
    size_t limit=64;
protected:
    std::streamsize xsputn(const char* s,std::streamsize n) override {
        if(n<=0)return 0;
        if(captured<limit){
            size_t take=std::min<size_t>(size_t(n),limit-captured);
            std::memcpy(buf+captured,s,take);
            captured+=take;
        }
        return captured>=limit?0:n;
    }
    int_type overflow(int_type ch) override {
        if(ch==traits_type::eof())return traits_type::eof();
        if(captured<limit)buf[captured++]=static_cast<unsigned char>(ch);
        return captured>=limit?traits_type::eof():ch;
    }
};
static bool probeEncryptedItem(BitArchiveReader& reader,uint32_t itemIndex){
    uint64_t sz=propertyUInt(reader.itemProperty(itemIndex,BitProperty::Size));
    if(sz<=16ull*1024*1024){
        reader.testItem(itemIndex);
        return true;
    }
    auto path=reader.itemProperty(itemIndex,BitProperty::Path).getString();
    auto magic=expectedMagicForPath(path);
    if(!magic){
        reader.testItem(itemIndex);
        return true;
    }
    PrefixCaptureBuf cap;
    cap.limit=std::max<size_t>(32,magic->offset+magic->len);
    std::ostream os(&cap);
    try{
        reader.extractTo(os,itemIndex);
    }catch(const BitException&){
        if(cap.captured<magic->offset+magic->len)throw;
    }
    return cap.captured>=magic->offset+magic->len&&std::memcmp(cap.buf+magic->offset,magic->bytes,magic->len)==0;
}
static std::optional<uint32_t> encryptedProbe(const BitArchiveReader& reader) {
    std::optional<uint32_t> best,bestMagic,empty;
    uint64_t cost=UINT64_MAX,magicCost=UINT64_MAX;
    bool solid=false; auto solidProp=reader.archiveProperty(BitProperty::Solid);
    if(solidProp.isBool()) solid=solidProp.getBool();
    for(uint32_t i=0;i<reader.itemsCount();++i) {
        if(reader.isItemFolder(i)||!reader.isItemEncrypted(i)) continue;
        auto size=propertyUInt(reader.itemProperty(i,BitProperty::Size));
        if(!size){if(!empty)empty=i;continue;} // Prefer actual data; keep an empty-only archive verifiable.
        if(size>16ull*1024*1024){
            auto pack=propertyUInt(reader.itemProperty(i,BitProperty::PackSize));
            if(pack>0&&expectedMagicForPath(reader.itemProperty(i,BitProperty::Path).getString())){
                if(!bestMagic||size<magicCost){bestMagic=i;magicCost=size;}
            }
        }
        if(solid&&!best){best=i;cost=size;if(size<=16ull*1024*1024)return i;continue;}
        if(!best||size<cost) {best=i;cost=size;}
    }
    if(best&&cost<=16ull*1024*1024)return best;
    if(bestMagic)return bestMagic;
    return best?best:empty;
}
static uint64_t missingSevenZipBytes(const Input& input) {
    auto layout=sevenZipLayout(input);
    return layout&&layout->end>input.size?layout->end-input.size:0;
}
using PasswordSupplier = std::function<std::vector<std::wstring>()>;
static std::unique_ptr<Opened> selectArchive(Bit7zLibrary& lib,const Input& raw,const PasswordSupplier& passwordSupplier,
                                          const Progress& progress,bool deep,Result& result,std::wstring& used,bool metadataOnly=false) {
    std::string lastError;
    std::string incomplete;
    bool encodingIssue=false;
    std::optional<std::vector<std::wstring>> cachedPasswords;
    auto loadPasswords=[&]()->const std::vector<std::wstring>& {
        if(!cachedPasswords) cachedPasswords=passwordSupplier?passwordSupplier():std::vector<std::wstring>{L""};
        return *cachedPasswords;
    };
    auto tryInputs=[&](const std::vector<Input>& inputs)->std::unique_ptr<Opened> {
        for(const auto& input:inputs) {
            auto kind=signature(input);
            bool rarEncHeader=(kind==L"rar"&&isEncryptedRarHeader(input));
            if(!input.recoveryPrefix&&!input.headerPatched&&(rarEncHeader||sevenZipLayout(input).has_value()||input.formatHint==L"zip")){result.type=kind.empty()?input.formatHint:kind;result.offset=input.offset;result.apate=input.apate;}
            if(auto missing=missingSevenZipBytes(input)) {
                result.type=L"7z";result.offset=input.offset;result.apate=input.apate;
                result.status=L"missing_volume";
                incomplete=utf8(L"已识别为 7z，但当前文件或卷组还缺 "+std::to_wstring(missing)+L" 字节。请补齐后续分卷；原文件已保留。");
                continue;
            }
            bool encryptedHeader=!input.recoveryProbe.empty();
            if(auto layout=sevenZipLayout(input);layout&&layout->end<=input.size&&layout->headerSize<=4096){
                std::vector<unsigned char> header(size_t(layout->headerSize));
                input.read(layout->headerOffset,header.data(),header.size());
                const unsigned char aes[]{6,0xf1,7,1};
                encryptedHeader|=!header.empty()&&header[0]==0x17&&crc32(header.data(),header.size())==layout->headerCrc&&std::search(header.begin(),header.end(),std::begin(aes),std::end(aes))!=header.end();
            }
            if(rarEncHeader)encryptedHeader=true;
            if(encryptedHeader){result.encrypted=true;result.status=L"password_required";}
            bool stopInput=false,priorityAllowed=false;
            auto tryCandidates=[&](const std::vector<PasswordCandidate>& filtered,bool forceBodyVerify)->std::unique_ptr<Opened>{
                auto usablePasswords=std::count_if(filtered.begin(),filtered.end(),[](const auto& p){return !p.value.empty()&&p.usable;});
                for(size_t p=0;p<filtered.size();++p) {
                    bool openedMetadata=false,counted=false;
                    bool verifiedHeader=false,verifiedBody=false;
                    const auto& candidate=filtered[p];
                    if(!candidate.usable){encodingIssue=true;continue;}
                    if(progress && !progress(L"验证密码",p,filtered.size(),ProgressUnit::Candidates)) throw Cancelled();
                    try {
                        if(!input.recoveryProbe.empty()&&!candidate.value.empty()){
                            ++result.attempts;counted=true;
                            std::string bytes(reinterpret_cast<const char*>(input.recoveryProbe.data()),input.recoveryProbe.size());
                            std::istringstream stream(bytes);BitArchiveReader probeReader(lib,stream,BitFormat::SevenZip,candidate.engineValue);
                            if(probeReader.itemsCount()!=1||propertyUInt(probeReader.itemProperty(0,BitProperty::Size))>64*1024*1024)continue;
                            std::ostringstream decoded;probeReader.extractTo(decoded,0);auto header=decoded.str();
                            if((crc32(header.data(),header.size())&input.recoveryCrcMask)!=input.recoveryCrc)continue;
                            verifiedHeader=true;
                        }
                        auto opened=std::make_unique<Opened>(lib,input,candidate.engineValue);
                        openedMetadata=true;
                        auto& reader=*opened->reader;
                        auto type=formatName(reader.detectedFormat());
                        if(type.empty()) {stopInput=true;break;} // Do not unpack arbitrary PE/media structures as archives.
                        if(propertyUInt(reader.archiveProperty(BitProperty::ErrorFlags))){if(encryptedHeader){if(!counted&&!candidate.value.empty())++result.attempts;continue;}stopInput=true;break;}
                        if((input.recoveryPrefix||input.headerPatched)&&!reader.itemsCount())continue;
                        result.type=type;result.offset=input.offset;result.apate=input.apate;
                        if(input.missingVolume){result.type=type;result.recovered=true;result.encrypted=encryptedProbe(reader).has_value();result.status=L"missing_volume";used.clear();return opened;}
                        auto probe=encryptedProbe(reader);
                        result.encrypted=probe.has_value()||encryptedHeader;
                        if(encryptedHeader&&!candidate.value.empty()&&!counted){++result.attempts;counted=true;}
                        if(probe&&!encryptedHeader&&!metadataOnly) {
                            if(candidate.value.empty()){result.status=L"password_required";auto size=reader.itemProperty(*probe,BitProperty::Size);priorityAllowed=kind==L"zip"&&(size.isUInt32()||size.isUInt64())&&propertyUInt(size)<=1024*1024;continue;}
                            if(!counted){++result.attempts;counted=true;}
                            setCallbacks(reader,progress,L"快速验证密码");
                            if(usablePasswords>1||forceBodyVerify){if(!probeEncryptedItem(reader,*probe)){result.status=L"password_required";continue;}verifiedBody=true;}
                        }
                        result.encrypted=probe.has_value()||encryptedHeader;
                        result.type=type; result.offset=input.offset; result.apate=input.apate;
                        result.recovered=input.recoveryPrefix!=0||input.headerPatched;result.passwordVerified=verifiedHeader||verifiedBody||encryptedHeader;
                        result.status=L"identified";
                        result.engineError.clear();
                        used=candidate.value;
                        return opened;
                    } catch(const BitException& e) {
                        if(isCancelled(e))throw Cancelled();
                        lastError=e.code().category().name()+std::string(" ")+std::to_string(e.code().value());
                        result.engineError=wide(lastError);
                        if(e.code()==BitFailureSource::WrongPassword) {if(!openedMetadata){encryptedHeader=true;result.type=kind;result.encrypted=true;result.status=L"password_required";}if(!counted&&!candidate.value.empty())++result.attempts;continue;}
                        if(counted&&openedMetadata&&(e.code()==BitFailureSource::CRCError||e.code()==BitFailureSource::DataError)){result.status=L"password_required";continue;}
                        if(forceBodyVerify&&openedMetadata){result.status=L"verification_failed";throw;}
                        if(progress && !progress(L"识别文件",0,0,ProgressUnit::None)) throw Cancelled();
                        // Encrypted headers (7z/RAR4/RAR5) may throw generic HeadersError/DataError/Fail (e.g. bit7z 14) on wrong password.
                        if(encryptedHeader && !openedMetadata && p+1<filtered.size()) {
                            if(!counted&&!candidate.value.empty())++result.attempts;
                            continue;
                        }
                        stopInput=true;break;
                    }
                }
                return {};
            };
            if(kind!=L"zip"){
                if(!encryptedHeader){
                    if(auto opened=tryCandidates({{L"",L""}},false))return opened;
                    if(stopInput)continue;
                    if(!encryptedHeader&&result.status!=L"password_required"&&!input.recoveryPrefix&&!input.headerPatched)continue;
                }
                const auto& passwords=loadPasswords();
                std::vector<std::wstring> remaining;
                remaining.reserve(passwords.size());
                for(const auto& value:passwords)if(!value.empty())remaining.push_back(value);
                if(remaining.empty())continue;
                auto all=zipPasswordCandidates(input,remaining,progress);
                if(metadataOnly||all.size()<=4){
                    if(auto opened=tryCandidates(all,false))return opened;
                    continue;
                }
                // Try top 2 priority candidates serially; parallelize bulk tail for 7z/RAR.
                size_t serialCount=std::min<size_t>(2,all.size());
                std::vector<PasswordCandidate> head(all.begin(),all.begin()+ptrdiff_t(serialCount));
                if(auto opened=tryCandidates(head,false))return opened;
                if(stopInput||serialCount>=all.size())continue;
                if(!encryptedHeader&&result.status!=L"password_required")continue;

                std::vector<PasswordCandidate> tail(all.begin()+ptrdiff_t(serialCount),all.end());
                unsigned hw=std::max(1u,std::thread::hardware_concurrency());
                unsigned workers=std::min<unsigned>({16u,hw,unsigned(tail.size())});
                if(workers<=1){
                    if(auto opened=tryCandidates(tail,false))return opened;
                    continue;
                }
                std::atomic_size_t next{0},done{0},attempts{0};
                std::atomic_bool found{false},cancel{false};
                std::mutex matchMutex,progressMutex;
                std::unique_ptr<Opened> matched;
                std::wstring matchedPassword;
                std::wstring matchedType;
                bool matchedEncrypted=encryptedHeader;
                std::vector<std::jthread> threads;
                threads.reserve(workers);
                for(unsigned w=0;w<workers;++w){
                    threads.emplace_back([&]{
                        while(!found.load(std::memory_order_acquire)&&!cancel.load(std::memory_order_relaxed)){
                            size_t idx=next.fetch_add(1,std::memory_order_relaxed);
                            if(idx>=tail.size())break;
                            const auto& cand=tail[idx];
                            if(!cand.usable||cand.value.empty()){done.fetch_add(1,std::memory_order_relaxed);continue;}
                            if(progress){
                                std::unique_lock plock(progressMutex,std::try_to_lock);
                                if(plock.owns_lock()&&!progress(L"验证密码",serialCount+done.load(std::memory_order_relaxed),all.size(),ProgressUnit::Candidates)){
                                    cancel.store(true,std::memory_order_relaxed);break;
                                }
                            }
                            attempts.fetch_add(1,std::memory_order_relaxed);
                            try{
                                if(!input.recoveryProbe.empty()){
                                    std::string bytes(reinterpret_cast<const char*>(input.recoveryProbe.data()),input.recoveryProbe.size());
                                    std::istringstream stream(bytes);BitArchiveReader probeReader(lib,stream,BitFormat::SevenZip,cand.engineValue);
                                    if(probeReader.itemsCount()!=1||propertyUInt(probeReader.itemProperty(0,BitProperty::Size))>64*1024*1024){done.fetch_add(1,std::memory_order_relaxed);continue;}
                                    std::ostringstream decoded;probeReader.extractTo(decoded,0);auto header=decoded.str();
                                    if((crc32(header.data(),header.size())&input.recoveryCrcMask)!=input.recoveryCrc){done.fetch_add(1,std::memory_order_relaxed);continue;}
                                }
                                auto candOpened=std::make_unique<Opened>(lib,input,cand.engineValue);
                                auto& candReader=*candOpened->reader;
                                auto ctype=formatName(candReader.detectedFormat());
                                if(ctype.empty()||propertyUInt(candReader.archiveProperty(BitProperty::ErrorFlags))){done.fetch_add(1,std::memory_order_relaxed);continue;}
                                if((input.recoveryPrefix||input.headerPatched)&&!candReader.itemsCount()){done.fetch_add(1,std::memory_order_relaxed);continue;}
                                auto cprobe=encryptedProbe(candReader);
                                if(cprobe&&!encryptedHeader){
                                    candReader.setProgressCallback([&](uint64_t){return !found.load(std::memory_order_relaxed)&&!cancel.load(std::memory_order_relaxed);});
                                    if(!probeEncryptedItem(candReader,*cprobe)){done.fetch_add(1,std::memory_order_relaxed);continue;}
                                }
                                std::scoped_lock lock(matchMutex);
                                if(!found.exchange(true,std::memory_order_acq_rel)){
                                    matched=std::move(candOpened);
                                    matchedPassword=cand.value;
                                    matchedType=ctype;
                                    matchedEncrypted=cprobe.has_value()||encryptedHeader;
                                }
                                break;
                            }catch(const BitException& e){
                                if(isCancelled(e))break;
                            }catch(...){}
                            done.fetch_add(1,std::memory_order_relaxed);
                        }
                    });
                }
                for(auto& t:threads)t.join();
                result.attempts+=unsigned(attempts.load(std::memory_order_relaxed));
                if(cancel)throw Cancelled();
                if(matched){
                    result.type=matchedType;result.offset=input.offset;result.apate=input.apate;
                    result.encrypted=matchedEncrypted;result.recovered=input.recoveryPrefix!=0||input.headerPatched;
                    result.passwordVerified=true;result.status=L"identified";result.engineError.clear();
                    used=matchedPassword;
                    return matched;
                }
                continue;
            }
            // Opening ZIP metadata needs no key. Keep expensive prechecks and ranking lazy.
            if(auto opened=tryCandidates({{L"",L""}},false))return opened;
            if(stopInput)continue;
            const auto& passwords=loadPasswords();
            std::vector<std::wstring> remaining;for(const auto& value:passwords)if(!value.empty())remaining.push_back(value);
            size_t prefix=priorityAllowed?std::min<size_t>(4,remaining.size()):0;
            if(prefix){
                std::vector<std::wstring> preferred(remaining.begin(),remaining.begin()+ptrdiff_t(prefix));
                if(auto opened=tryCandidates(zipPasswordCandidates(input,preferred,progress),true))return opened;
            }
            if(!stopInput&&prefix<remaining.size()){
                std::vector<std::wstring> rest(remaining.begin()+ptrdiff_t(prefix),remaining.end());
                if(auto opened=tryCandidates(zipPasswordCandidates(input,rest,progress),false))return opened;
            }

        }
        return {};
    };
    if(auto opened=tryInputs(identifyInputs(raw,progress,false))) return opened;
    if(deep && signature(raw).empty()) {
        std::unique_ptr<Opened> found;
        findEmbedded(raw,progress,[&](const Input& candidate){found=tryInputs({candidate});return bool(found);});
        if(found) return found;
    }
    if(encodingIssue)throw std::runtime_error(utf8(L"ZIP 密码校验已匹配，但当前系统代码页无法无损传给解压引擎。原文件已保留。"));
    if(!incomplete.empty())throw std::runtime_error(incomplete);
    if(result.status==L"password_required")throw std::runtime_error(utf8(L"已识别为 "+result.type+L"，现有密码未通过验证。可在密码库补充密码；也不能排除数据损坏。"));
    if(result.status.empty())result.status=result.type.empty()?L"not_archive":L"verification_failed";
    throw std::runtime_error("Cannot open archive: "+lastError+". Password not matched, missing volume, damaged file or unsupported disguise. For renamed split files, add all volumes in order.");
}
static void validatePaths(const BitArchiveReader& reader) {
    std::unordered_set<std::wstring> paths;
    paths.reserve(reader.itemsCount());
    for(const auto& item:reader) {
        auto name=item.path(); std::replace(name.begin(),name.end(),L'/',L'\\');
        fs::path p(name);
        if(p.is_absolute()||p.has_root_name()||name.find(L':')!=std::wstring::npos||(!name.empty()&&name.front()==L'\\'))
            throw std::runtime_error("Archive contains an absolute output path");
        for(const auto& part:p) if(part==L"..") throw std::runtime_error("Archive output path leaves destination");
        auto hard=item.itemProperty(BitProperty::HardLink);
        if(item.isSymLink()||(hard.isString()&&!hard.getString().empty())) throw std::runtime_error("Archive contains a link; automatic extraction refused");
        if(!name.empty() && !paths.insert(lower(p.lexically_normal().wstring())).second)
            throw std::runtime_error("Archive contains duplicate output names");
    }
}
Engine::Engine(PasswordBook& p,fs::path lib):library_(lib.wstring()),passwords_(p) {}
static std::vector<fs::path> participatingVolumes(const Opened& opened);
static void archiveFailure(Result& result,const std::exception& error){
    const std::string message=error.what();result.note=errorText(error);if(isCancelled(error)){result.status=L"cancelled";return;}
    if(message.starts_with("Missing first")||message.starts_with("Missing middle")||message.starts_with("Missing RAR"))result.status=L"missing_volume";
    if(message.starts_with("Missing ZIP")){result.type=L"zip";result.status=L"missing_volume";}
    if(message.starts_with("Ambiguous split")){result.type=L"7z";result.status=L"ambiguous_volume";}
    if(message.starts_with("Ambiguous RAR")){result.type=L"rar";result.status=L"ambiguous_volume";}
    if(auto engine=dynamic_cast<const BitException*>(&error)){
        result.engineError=wide(engine->code().category().name())+L" "+std::to_wstring(engine->code().value());
        bool password=engine->code()==BitFailureSource::WrongPassword;
        bool data=engine->code()==BitFailureSource::CRCError||engine->code()==BitFailureSource::DataError;
        if(password||(data&&result.encrypted)){
            result.status=result.passwordVerified?L"verification_failed":L"password_required";
            result.note=result.passwordVerified?L"密码验证已通过，但正文校验失败。可能存在数据损坏或正文使用了不同密码；原包和已生成内容均保留。":L"现有密码未通过正文验证。请补充密码后重试；也不能排除数据损坏，原包和已生成内容均保留。";
        }else if(data)result.status=L"verification_failed";
    }
}
Result Engine::inspect(const std::vector<fs::path>& files,const Options& options,const Progress& progress) {
    return inspectInput(files,options,progress,options.volumesResolved);
}
Result Engine::list(const std::vector<fs::path>& files,const Options& options,const Progress& progress) {
    Result result;
    try {
        std::vector<fs::path> paths=files;
        if(!options.volumesResolved&&files.size()==1)paths=resolveVolumes(files.front(),progress);
        Input raw(paths);
        std::wstring used;
        auto opened=selectArchive(library_,raw,[&]{return passwords_.ranked(raw.path,options.password);},progress,options.deep,result,used,true);
        if(opened->source.missingVolume){result.status=L"missing_volume";result.note=L"已识别为 7z 续卷，缺少前部 "+std::to_wstring(opened->source.recoveryPrefix)+L" 字节。请补齐首卷，原文件保留。";return result;}
        const auto& reader=*opened->reader;
        result.entries.reserve(reader.itemsCount());
        for(uint32_t i=0;i<reader.itemsCount();++i){
            EntryInfo info;
            info.path=reader.itemProperty(i,BitProperty::Path).getString();
            info.isDir=reader.isItemFolder(i);
            info.encrypted=reader.isItemEncrypted(i);
            info.size=propertyUInt(reader.itemProperty(i,BitProperty::Size));
            info.packedSize=propertyUInt(reader.itemProperty(i,BitProperty::PackSize));
            info.crc=uint32_t(propertyUInt(reader.itemProperty(i,BitProperty::CRC)));
            if(!info.isDir)result.bytes+=info.size;
            result.entries.push_back(std::move(info));
        }
        result.archives=1;result.ok=true;result.status=L"listed";
        result.note=L"共 "+std::to_wstring(result.entries.size())+L" 项";
    }catch(const std::exception& e){archiveFailure(result,e);}
    return result;
}
Result Engine::inspectInput(const std::vector<fs::path>& files,const Options& options,const Progress& progress,bool volumesResolved) {
    Result result;bool missingFirst=false;
    try {
        std::vector<fs::path> paths=files;
        if(!volumesResolved&&files.size()==1){try{paths=resolveVolumes(files.front(),progress);}catch(const std::exception& e){if(!std::string(e.what()).starts_with("Missing first"))throw;missingFirst=true;}}
        Input raw(paths);
        std::wstring used; auto opened=selectArchive(library_,raw,[&]{return passwords_.ranked(raw.path,options.password);},progress,options.deep,result,used,!options.verifyData);
        if(opened->source.missingVolume){result.status=L"missing_volume";result.note=L"已识别为 7z 续卷，缺少前部 "+std::to_wstring(opened->source.recoveryPrefix)+L" 字节。请补齐首卷，原文件保留。";return result;}
        result.archives=1;
        for(const auto& item:*opened->reader) result.bytes+=item.size();
        if(options.verifyData){
            setCallbacks(*opened->reader,progress,L"完整校验");opened->reader->test();
            result.passwordVerified=result.encrypted;result.status=L"verified";result.sources=participatingVolumes(*opened);
        }
        result.ok=true;
        result.note=documentContainer(*opened->reader)?L"正常文档或应用容器":result.recovered?(opened->source.recoveryReverse?L"倒序与头部已重建，解压时校验正文":L"头部已重建，解压时校验正文"):result.apate?L"apate 头部伪装":result.offset?L"发现内嵌压缩包":lower(raw.path.extension().wstring())!=L"."+result.type?L"内容格式与后缀不同":L"标准压缩包";
        if(raw.files.size()>1)result.note+=L"；已自动组合 "+std::to_wstring(raw.files.size())+L" 卷";
        if(options.verifyData)result.note=L"完整校验通过，未生成解压文件";
    } catch(const std::exception& e) {
        result.note=errorText(e);if(isCancelled(e)){result.status=L"cancelled";return result;}auto message=std::string(e.what());
        if(missingFirst){result.status=L"missing_volume";result.note=L"找不到首卷，请补齐首卷，或手工确认改名分卷的顺序。";}
        if(message.starts_with("Ambiguous split volume")){result.type=L"7z";result.status=L"ambiguous_volume";}
        if(message.starts_with("Ambiguous RAR")){result.type=L"rar";result.status=L"ambiguous_volume";}
        if(message.starts_with("Missing RAR")){result.type=L"rar";result.status=L"missing_volume";}
        if(message.starts_with("Missing ZIP")){result.type=L"zip";result.status=L"missing_volume";}
        if(message.starts_with("Missing middle volume"))result.status=L"missing_volume";
        if(options.verifyData&&!result.type.empty()&&result.status!=L"password_required"&&result.status!=L"missing_volume"&&result.status!=L"ambiguous_volume"){
            result.status=L"verification_failed";result.note=L"完整校验未通过，原文件保留。";
        }
    }
    return result;
}
static std::mutex gOutputDirMutex;
static fs::path createUniqueOutputFolder(const fs::path& source,const fs::path& parent) {
    auto name=source.stem().wstring();
    if(isFirstNumberedVolume(source))name=source.stem().stem().wstring();
    std::scoped_lock lock(gOutputDirMutex);
    auto target=uniquePath((parent.empty()?source.parent_path():parent)/name);
    fs::create_directories(target);
    return target;
}
static bool matchGlob(const std::wstring& pat,const std::wstring& text){
    size_t p=0,t=0,star=std::wstring::npos,match=0;
    while(t<text.size()){
        if(p<pat.size()&&(pat[p]==L'?'||towlower(pat[p])==towlower(text[t]))){++p;++t;}
        else if(p<pat.size()&&pat[p]==L'*'){star=p++;match=t;}
        else if(star!=std::wstring::npos){p=star+1;t=++match;}
        else return false;
    }
    while(p<pat.size()&&pat[p]==L'*')++p;
    return p==pat.size();
}
static bool entryMatchesFilters(const std::wstring& rawPath,const Options& options){
    std::wstring norm=rawPath;std::replace(norm.begin(),norm.end(),L'\\',L'/');
    auto slash=norm.rfind(L'/');
    std::wstring base=(slash==std::wstring::npos)?norm:norm.substr(slash+1);
    auto matchAny=[&](const std::vector<std::wstring>& patterns){
        return std::any_of(patterns.begin(),patterns.end(),[&](const std::wstring& pat){
            return matchGlob(pat,norm)||matchGlob(pat,base);
        });
    };
    if(!options.includePatterns.empty()&&!matchAny(options.includePatterns))return false;
    if(!options.excludePatterns.empty()&&matchAny(options.excludePatterns))return false;
    return true;
}
static fs::path unwrapSmartFolder(fs::path output){
    std::error_code ec;
    fs::path singleDir;
    unsigned count=0;
    for(const auto& entry:fs::directory_iterator(output,ec)){
        if(ec)return output;
        if(++count>1)return output;
        if(!entry.is_directory(ec)||ec)return output;
        singleDir=entry.path();
    }
    if(count!=1||singleDir.empty())return output;
    std::scoped_lock lock(gOutputDirMutex);
    auto parent=output.parent_path();
    if(lower(singleDir.filename().wstring())==lower(output.filename().wstring())){
        auto temp=uniquePath(parent/(output.filename().wstring()+L"._unwrap"));
        fs::rename(singleDir,temp,ec);if(ec)return output;
        for(const auto& item:fs::directory_iterator(temp,ec)){
            if(ec)break;
            fs::rename(item.path(),output/item.path().filename(),ec);
            if(ec)break;
        }
        fs::remove(temp,ec);
        return output;
    }
    auto target=uniquePath(parent/singleDir.filename());
    fs::rename(singleDir,target,ec);
    if(ec)return output;
    fs::remove(output,ec);
    return target;
}
static bool extractParallelZip(Bit7zLibrary& lib,const Opened& opened,const fs::path& output,const Progress& progress,const std::wstring& phase,unsigned requestedThreads,const std::vector<uint32_t>* selectedIndices=nullptr) {
    const auto& reader=*opened.reader;
    if(reader.detectedFormat()!=BitFormat::Zip||opened.source.nativeVolumes)return false;
    unsigned hw=std::max(1u,std::thread::hardware_concurrency());
    unsigned maxWorkers=requestedThreads==1?1u:(requestedThreads>1?std::min(requestedThreads,16u):std::min(8u,hw));
    if(maxWorkers<2)return false;
    uint32_t count=selectedIndices?uint32_t(selectedIndices->size()):reader.itemsCount();
    if(count<2)return false;
    struct Entry{uint32_t index;uint64_t size;uint64_t weight;};
    std::vector<Entry> files;
    files.reserve(count);
    std::vector<fs::path> dirs;
    uint64_t totalBytes=0;
    for(uint32_t pos=0;pos<count;++pos){
        uint32_t i=selectedIndices?(*selectedIndices)[pos]:pos;
        if(reader.isItemFolder(i)){
            auto p=reader.itemProperty(i,BitProperty::Path).getString();
            if(!p.empty())dirs.push_back(output/fs::path(p));
        }else{
            uint64_t sz=propertyUInt(reader.itemProperty(i,BitProperty::Size));
            uint64_t pack=propertyUInt(reader.itemProperty(i,BitProperty::PackSize));
            totalBytes+=sz;
            files.push_back({i,sz,std::max(sz,pack)});
        }
    }
    bool enoughWork=(files.size()>=16&&totalBytes>=512ull*1024)||(files.size()>=2&&totalBytes>=4ull*1024*1024);
    if(!enoughWork)return false;
    unsigned workers=std::min<unsigned>(maxWorkers,unsigned(files.size()>=16?files.size()/4:files.size()));
    if(workers<2)return false;

    // Pre-create all directories on the calling thread to avoid concurrent CreateDirectory races.
    std::unordered_set<std::wstring> createdDirs;
    auto ensureDir=[&](const fs::path& dir){
        if(dir.empty())return;
        auto key=lower(dir.wstring());
        if(createdDirs.insert(key).second)fs::create_directories(dir);
    };
    for(const auto& d:dirs)ensureDir(d);
    for(const auto& entry:files){
        auto p=reader.itemProperty(entry.index,BitProperty::Path).getString();
        if(!p.empty())ensureDir((output/fs::path(p)).parent_path());
    }

    // Greedy LPT load balancing by max(Size, PackSize), then sort each bucket ascending for sequential I/O.
    std::sort(files.begin(),files.end(),[](const Entry& a,const Entry& b){return a.weight>b.weight;});
    std::vector<std::vector<uint32_t>> buckets(workers);
    std::vector<uint64_t> loads(workers,0);
    for(const auto& entry:files){
        size_t best=size_t(std::min_element(loads.begin(),loads.end())-loads.begin());
        buckets[best].push_back(entry.index);
        loads[best]+=entry.weight+4096;
    }
    for(auto& b:buckets)std::sort(b.begin(),b.end());

    if(progress&&!progress(phase,0,totalBytes,ProgressUnit::Bytes))throw Cancelled();

    std::atomic<uint64_t> doneBytes{0};
    std::atomic<bool> cancel{false};
    std::mutex progressMutex,errorMutex;
    std::exception_ptr firstError;

    std::vector<std::jthread> threads;
    threads.reserve(workers);
    for(unsigned w=0;w<workers;++w){
        if(buckets[w].empty())continue;
        threads.emplace_back([&,w]{
            try{
                Opened worker(lib,opened.source,opened.enginePassword);
                auto& wr=*worker.reader;
                wr.setOverwriteMode(OverwriteMode::None);
                uint64_t prev=0;
                wr.setProgressCallback([&](uint64_t n)->bool{
                    if(cancel.load(std::memory_order_relaxed))return false;
                    uint64_t delta=n>prev?n-prev:0;
                    prev=n;
                    uint64_t agg=doneBytes.fetch_add(delta,std::memory_order_relaxed)+delta;
                    if(progress){
                        std::unique_lock lock(progressMutex,std::try_to_lock);
                        if(lock.owns_lock()){
                            if(!progress(phase,std::min(agg,totalBytes),totalBytes,ProgressUnit::Bytes)){
                                cancel.store(true,std::memory_order_relaxed);
                                return false;
                            }
                        }
                    }
                    return !cancel.load(std::memory_order_relaxed);
                });
                wr.extractTo(output.wstring(),buckets[w]);
            }catch(...){
                cancel.store(true,std::memory_order_relaxed);
                std::scoped_lock lock(errorMutex);
                if(!firstError)firstError=std::current_exception();
            }
        });
    }
    for(auto& t:threads)t.join();
    if(firstError)std::rethrow_exception(firstError);
    if(cancel)throw Cancelled();
    if(progress&&!progress(phase,totalBytes,totalBytes,ProgressUnit::Bytes))throw Cancelled();
    return true;
}
Result Engine::scan(const fs::path& directory,const Options& options,const Progress& progress,
                    const std::function<void(const std::vector<fs::path>&,const Result&)>& found){
    Result summary;std::unordered_set<std::wstring> handled;VolumeResolver volumes;unsigned unreadable=0;
    try{
        auto skipProblem=[&](const fs::path& path){++unreadable;++summary.skippedFiles;if(summary.failedFile.empty())summary.failedFile=path;};
        auto visit=[&](const fs::directory_entry& entry){
            std::error_code error;auto status=entry.symlink_status(error);if(error){skipProblem(entry.path());return;}if(fs::is_symlink(status)||!fs::is_regular_file(status))return;
            if(progress&&!progress(L"扫描目录",summary.scannedFiles,0,ProgressUnit::Files))throw Cancelled();
            ++summary.scannedFiles;auto size=fs::file_size(entry.path(),error);if(error){skipProblem(entry.path());return;}summary.bytes+=size;
            std::vector<fs::path> files{entry.path()};
            bool resolved=false;
            try{files=volumes.resolve(entry.path(),progress);resolved=true;}catch(const Cancelled&){throw;}catch(const std::exception&){}
            if(!handled.insert(lower(files.front().wstring())).second){++summary.skippedFiles;return;}
            if(resolved&&files.size()==1&&!archiveExtension(entry.path())){
                try{
                    Input probe(files);
                    if(!hasArchiveCandidate(probe,progress,options.deep)){++summary.skippedFiles;return;}
                }catch(const Cancelled&){throw;}catch(const std::exception&){}
            }
            auto check=inspectInput(files,options,progress,resolved);if(check.status==L"cancelled")throw Cancelled();
            if(progress&&!progress(L"扫描目录",summary.scannedFiles,0,ProgressUnit::Files))throw Cancelled();
            bool document=check.ok&&check.note==L"正常文档或应用容器";
            if(!document&&(check.ok||!check.type.empty()||check.status==L"missing_volume"||archiveExtension(entry.path()))){
                if(found)found(files,check);
                ++summary.archives;
            }else ++summary.skippedFiles;
        };
        std::error_code error;fs::directory_iterator root(directory,error);if(error)throw fs::filesystem_error("Cannot open scan directory",directory,error);
        if(options.scanRecursive){
            for(auto it=fs::recursive_directory_iterator(directory,fs::directory_options::skip_permission_denied);it!=fs::recursive_directory_iterator();it.increment(error)){
                if(error)throw fs::filesystem_error("Cannot continue scan directory",directory,error);
                visit(*it);
            }
            if(error)throw fs::filesystem_error("Cannot continue scan directory",directory,error);
        }else {for(;root!=fs::directory_iterator();root.increment(error)){if(error)throw fs::filesystem_error("Cannot continue scan directory",directory,error);visit(*root);}if(error)throw fs::filesystem_error("Cannot continue scan directory",directory,error);}
        summary.ok=true;summary.status=unreadable?L"scanned_with_skips":L"scanned";summary.note=L"扫描 "+std::to_wstring(summary.scannedFiles)+L" 个文件，找到 "+std::to_wstring(summary.archives)+L" 组压缩包或需处理的分卷";if(unreadable)summary.note+=L"；有 "+std::to_wstring(unreadable)+L" 项变化或无法访问，已跳过，其余继续";
    }catch(const std::exception& e){summary.status=isCancelled(e)?L"cancelled":L"scan_incomplete";summary.note=errorText(e);}
    return summary;
}
static std::vector<fs::path> participatingVolumes(const Opened& opened) {
    const auto& raw=opened.source;
    const auto& reader=*opened.reader;
    if(raw.nativeVolumes){
        auto paths=raw.paths();
        if(reader.volumesCount()!=paths.size()||std::any_of(paths.begin(),paths.end(),[&](const auto& path){return std::find(opened.usedVolumes->begin(),opened.usedVolumes->end(),path)==opened.usedVolumes->end();}))throw std::runtime_error("Cannot confirm all participating volumes; original set kept");
        return paths;
    }
    if(raw.files.size()>1&&!opened.manualRar){
        auto offset=propertyUInt(reader.archiveProperty(BitProperty::Offset));
        if(offset>raw.size)throw std::runtime_error("Cannot confirm all participating volumes");
        auto length=propertyUInt(reader.archiveProperty(BitProperty::PhySize));
        if(!length||length>raw.size-offset)length=raw.size-offset;
        auto begin=raw.offset+offset,end=begin+length;
        std::vector<fs::path> paths;
        for(size_t i=0;i<raw.files.size();++i){
            if(raw.starts[i]<end&&raw.starts[i]+raw.files[i]->size>begin&&std::find(paths.begin(),paths.end(),raw.files[i]->path)==paths.end())paths.push_back(raw.files[i]->path);
        }
        if(paths.empty())throw std::runtime_error("Cannot confirm all participating volumes");
        return paths;
    }
    auto paths=*opened.usedVolumes;
    auto expected=reader.isMultiVolume()?reader.volumesCount():1;
    if(expected>paths.size())throw std::runtime_error("Cannot confirm all participating volumes; original set kept");
    paths.resize(expected);
    return paths;
}
static void appendSmartBruteforce(const fs::path& file,std::vector<std::wstring>& ranked){
    std::unordered_set<std::wstring> seen(ranked.begin(),ranked.end());
    auto push=[&](std::wstring v){if(!v.empty()&&seen.insert(v).second)ranked.push_back(std::move(v));};
    // Tier 1: Filename & parent directory derivations + top common netdisk passwords
    auto stem=file.stem().wstring();
    push(stem);push(lower(stem));
    std::wstring digitsOnly;
    for(wchar_t c:stem)if(c>=L'0'&&c<=L'9')digitsOnly.push_back(c);
    if(digitsOnly.size()>=2&&digitsOnly.size()<=12)push(digitsOnly);
    if(file.has_parent_path()){
        auto pdir=file.parent_path().filename().wstring();
        push(pdir);push(lower(pdir));
    }
    static const wchar_t* const common[]={
        L"123",L"1234",L"12345",L"123456",L"1234567",L"12345678",L"123456789",L"1234567890",
        L"0000",L"000000",L"1111",L"111111",L"2222",L"222222",L"333333",L"444444",
        L"520",L"5201314",L"555555",L"666",L"6666",L"666666",L"777777",L"888",L"8888",L"888888",L"999999",
        L"012345",L"654321",L"123123",L"112233",L"123321",L"147258",L"2580",L"147258369",
        L"password",L"admin",L"root",L"test",L"qwerty",L"asdfgh",L"zxcvbnm",
        L"abc123",L"a123456",L"aa123456",L"abc123456",L"1qaz2wsx",L"qwer1234",L"1234qwer",
        L"2020",L"2021",L"2022",L"2023",L"2024",L"2025",L"2026"
    };
    for(const wchar_t* w:common)push(w);
    // Tier 2: Bounded 1..4-digit numeric PINs (0..9, 00..99, 000..999, 0000..9999 = 11,110 candidates)
    ranked.reserve(ranked.size()+11110);
    wchar_t buf[8];
    for(unsigned d=1;d<=4;++d){
        unsigned lim=1;for(unsigned k=0;k<d;++k)lim*=10;
        for(unsigned v=0;v<lim;++v){
            swprintf(buf,8,L"%0*u",int(d),v);
            push(buf);
        }
    }
}
void Engine::extractOne(const std::vector<fs::path>& files,const Options& options,const Progress& progress,
                        const std::wstring& preferred,unsigned depth,Result& result,std::vector<fs::path>& cleanup,std::vector<fs::path>& rootVolumes) {
    if(depth>32) throw std::runtime_error("Nested archive depth exceeds 32; remaining archive kept");
    Result current;std::wstring used;std::unique_ptr<Opened> opened;fs::path output;
    // Only this level's identification/extraction errors are classified here.
    // Recursive failures already carry the failing inner archive's context.
    try{
        Input raw(files.size()==1&&!options.volumesResolved?resolveVolumes(files.front(),progress):files);
        const auto& preferredPassword=!options.password.empty()?options.password:preferred;
        opened=selectArchive(library_,raw,[&]{
            auto ranked=passwords_.ranked(raw.path,preferredPassword);
            if(options.smartBruteforce)appendSmartBruteforce(raw.path,ranked);
            return ranked;
        },progress,options.deep,current,used);
        if(opened->source.missingVolume)throw std::runtime_error("Missing first volume; only continuation metadata is present");
        if(documentContainer(*opened->reader)) {
            if(depth)return;
            if(!options.allowContainer)throw std::runtime_error("This is a normal document or application container. Use explicit container extraction to unpack it; original kept.");
        }
        validatePaths(*opened->reader);
        output=createUniqueOutputFolder(raw.path,options.output);
    }catch(const std::exception& error){
        archiveFailure(current,error);
        if(!depth)result=current;
        else {result.status=current.status;result.engineError=current.engineError;result.note=current.note;result.attempts+=current.attempts;}
        throw;
    }
    auto& reader=*opened->reader;const auto& raw=opened->source;
    if(!depth){result.output=output;result.type=current.type;result.offset=current.offset;result.apate=current.apate;result.encrypted=current.encrypted;result.recovered=current.recovered;result.status=current.status;result.passwordVerified=current.passwordVerified;}
    if(!depth&&options.outputReady)options.outputReady(output);
    result.recovered|=current.recovered;result.attempts+=current.attempts;
    const auto extractPhase=L"解压 "+raw.path.filename().wstring();
    bool hasFilter=!options.includePatterns.empty()||!options.excludePatterns.empty();
    std::vector<uint32_t> selectedIndices;
    if(hasFilter){
        for(uint32_t i=0;i<reader.itemsCount();++i){
            if(!reader.isItemFolder(i)&&entryMatchesFilters(reader.itemProperty(i,BitProperty::Path).getString(),options))
                selectedIndices.push_back(i);
        }
    }
    try{
        if(hasFilter){
            if(!selectedIndices.empty()){
                if(!extractParallelZip(library_,*opened,output,progress,extractPhase,options.threads,&selectedIndices)){
                    setCallbacks(reader,progress,extractPhase);reader.setOverwriteMode(OverwriteMode::None);
                    reader.extractTo(output.wstring(),selectedIndices);
                }
            }
        }else if(!extractParallelZip(library_,*opened,output,progress,extractPhase,options.threads)){
            setCallbacks(reader,progress,extractPhase);reader.setOverwriteMode(OverwriteMode::None);
            reader.extractTo(output.wstring()); // Full CRC/MAC validation belongs to the mature engine.
        }
    }
    catch(const std::exception& error){
        archiveFailure(current,error);result.status=current.status;result.engineError=current.engineError;result.note=current.note;throw;
    }
    ++result.archives;
    if(!used.empty()) {passwords_.success(used,raw.path);std::scoped_lock lock(batchMutex_);batchPassword_=used;}
    if(options.smartFolder&&!depth&&!hasFilter){
        output=unwrapSmartFolder(output);
        result.output=output;
    }
    std::vector<fs::path> children;
    for(uint32_t i=0;i<reader.itemsCount();++i) {
        if(reader.isItemFolder(i))continue;
        auto itemPath=reader.itemProperty(i,BitProperty::Path).getString();
        if(hasFilter&&!entryMatchesFilters(itemPath,options))continue;
        auto relative=fs::path(itemPath);
        if(relative.empty()) relative=L"[Content]";
        auto p=output/relative; result.bytes+=propertyUInt(reader.itemProperty(i,BitProperty::Size));
        if(options.recursive && fs::is_regular_file(p)) children.push_back(p);
    }
    // Only inspect files created by this extraction, never rescan an existing destination tree.
    std::unordered_set<std::wstring> handled;VolumeResolver childVolumes;
    for(const auto& child:children) {
        if(progress && !progress(L"检查嵌套压缩包",0,0,ProgressUnit::None)) throw Cancelled();
        std::vector<fs::path> volumes{child};bool resolved=false;
        try{volumes=childVolumes.resolve(child,progress);resolved=true;}catch(const Cancelled&){throw;}catch(const std::exception&){}
        Options nested=options;nested.output=child.parent_path();nested.volumesResolved=resolved;nested.manualVolumes=false;
        auto volumeKey=lower(volumes.front().wstring());
        if(handled.contains(volumeKey))continue;
        bool likely=archiveExtension(child)||volumes.size()>1;
        if(!likely){
            Input probe({child});
            likely=!signature(probe).empty();
            if(!likely&&resolved){
                if(!hasArchiveCandidate(probe,progress,options.deep))continue;
            }
            if(!likely){
                auto check=inspect(volumes,nested,progress);if(check.status==L"cancelled")throw Cancelled();
                likely=check.ok||(!check.type.empty()&&check.status==L"password_required")||check.status==L"missing_volume";
            }
        }
        if(!likely) continue;
        handled.insert(volumeKey);
        result.failedFile=child;
        try{extractOne(volumes,nested,progress,used,depth+1,result,cleanup,rootVolumes);}
        catch(...){if(result.failedFile.empty())result.failedFile=child;throw;}
        result.failedFile.clear();
    }
    auto paths=participatingVolumes(*opened);
    if(!depth)rootVolumes=paths;
    cleanup.insert(cleanup.end(),paths.begin(),paths.end());
}
Result Engine::extract(const std::vector<fs::path>& files,const Options& options,const Progress& progress) {
    Result result;
    try {
        std::wstring preferred;
        {std::scoped_lock lock(batchMutex_);preferred=batchPassword_;}
        std::vector<fs::path> cleanup,rootVolumes;
        extractOne(files,options,progress,preferred,0,result,cleanup,rootVolumes);
        if(progress&&!progress(L"准备完成任务",result.bytes,result.bytes,ProgressUnit::Bytes))throw Cancelled();
        // All mappings/readers are closed, all nested outputs succeeded before any source recycling.
        result.sources=cleanup;
        bool retained=options.retainSources&&options.retainSources(cleanup,rootVolumes);
        // Automatic resolution is permission to read, not to recycle a sibling
        // task's output. CLI path lists and explicit GUI groups retain their policy.
        const bool manual=options.manualVolumes||(!options.volumesResolved&&files.size()>1);
        bool borrowed=options.recycle&&!manual&&std::any_of(rootVolumes.begin(),rootVolumes.end(),[&](const auto& p){
            return p.parent_path()!=rootVolumes.front().parent_path();
        });
        // extractOne appends the root set last. Check nested inputs separately.
        if(options.recycle&&!borrowed&&cleanup.size()>rootVolumes.size()){
            const auto root=fs::absolute(result.output).lexically_normal();
            borrowed=std::any_of(cleanup.begin(),cleanup.end()-ptrdiff_t(rootVolumes.size()),[&](const auto& p){
                auto relative=p.lexically_normal().lexically_relative(root);
                return relative.empty()||relative.is_absolute()||*relative.begin()==L"..";
            });
        }
        result.ok=true;
        result.status=L"extracted";result.passwordVerified=result.encrypted;
        if(borrowed)result.note=L"解压完成；自动配卷使用了其他目录的文件，已保留全部原包。";
        else if(options.recycle&&retained)result.note=L"解压完成；后续任务仍需读取这些原包，已保留。";
        else if(options.recycle && !recycleFiles(cleanup,progress)) result.note=L"解压完成；部分原包未能移入回收站";
        else result.note=options.recycle?L"解压完成，原包已移入回收站":L"解压完成，已保留原包";
        if(result.recovered)result.note+=L"；已重建压缩包头";
    } catch(const std::exception& e) {
        if(result.failedFile.empty()&&std::string(e.what()).starts_with("Missing first")){
            auto detail=inspect(files,options,progress);if(detail.status==L"cancelled"){result.status=detail.status;result.note=detail.note;return result;}if(detail.status==L"missing_volume")return detail;
        }
        if(isCancelled(e))result.status=L"cancelled";
        if(result.note.empty())result.note=errorText(e);
        if(!result.failedFile.empty())result.note=L"嵌套文件 "+result.failedFile.filename().wstring()+L"："+result.note;
    }
    return result;
}
Result Engine::restore(const std::vector<fs::path>& files,const Options& options,const Progress& progress) {
    Result result;
    try {
        Input raw(files.size()==1&&!options.volumesResolved?resolveVolumes(files.front(),progress):files);
        std::wstring used; auto opened=selectArchive(library_,raw,[&]{return passwords_.ranked(raw.path,options.password);},progress,options.deep,result,used,true);
        if(opened->source.missingVolume)throw std::runtime_error("Missing first volume; cannot restore incomplete data");
        auto parent=options.output.empty()?raw.path.parent_path():options.output;
        fs::create_directories(parent);
        std::vector<char> buffer(4*1024*1024);
        auto copy=[&](const Input& input,const fs::path& target){
            std::ofstream out(target,std::ios::binary);
            for(uint64_t at=0;at<input.size;){
                if(progress&&!progress(L"另存原始压缩包",at,input.size,ProgressUnit::Bytes))throw Cancelled();
                if(input.recoveryPrefix&&at==32&&at<input.recoveryPrefix){out.seekp(std::streamoff(input.recoveryPrefix));at=input.recoveryPrefix;continue;}
                auto n=input.read(at,buffer.data(),buffer.size());if(!n)throw std::runtime_error("Unexpected input end");
                out.write(buffer.data(),std::streamsize(n));if(!out)throw std::runtime_error("Cannot write restored archive");at+=n;
            }
            out.close();if(!out)throw std::runtime_error("Cannot finish restored archive");result.bytes+=input.size;
        };
        if(opened->source.nativeVolumes||(opened->reader->isMultiVolume()&&result.type==L"rar")){
            auto parts=participatingVolumes(*opened);
            result.output=uniquePath(parent/(raw.path.stem().wstring()+L".restored"));fs::create_directories(result.output);
            if(options.outputReady)options.outputReady(result.output);
            unsigned char head[12]{};raw.read(0,head,12);bool legacy=head[6]==0&&!(head[10]&0x10);
            for(size_t i=0;i<parts.size();++i){
                std::wstring name=L"archive.part"+std::to_wstring(i+1)+L".rar";
                if(opened->source.nativeVolumes){auto number=std::to_wstring(i+1);if(number.size()<2)number.insert(0,2-number.size(),L'0');name=i+1==parts.size()?L"archive.zip":L"archive.z"+number;}
                else if(legacy){wchar_t ext[12];if(i==0)name=L"archive.rar";else{swprintf(ext,12,L".%lc%02u",wchar_t(L'r'+(i-1)/100),unsigned((i-1)%100));name=L"archive"+std::wstring(ext);}}
                copy(Input({parts[i]}),result.output/name);
            }
        }else{
            auto input=opened->source;auto physical=propertyUInt(opened->reader->archiveProperty(BitProperty::PhySize));if(physical&&physical<input.size)input.size=physical;
            result.output=uniquePath(parent/(raw.path.stem().wstring()+L".restored."+result.type));if(options.outputReady)options.outputReady(result.output);copy(input,result.output);
        }
        result.ok=true;result.note=result.recovered?L"已另存重建的压缩包；缺失的非正文前缀留空，源文件保留":L"已另存原始压缩包，源文件保留";
    } catch(const std::exception& e) {archiveFailure(result,e);}
    return result;
}
Result Engine::compress(const std::vector<fs::path>& files,const fs::path& output,const std::wstring& password,const Progress& progress,const std::function<void(const fs::path&)>& outputReady,const CompressOptions& compressOptions) {
    Result result;
    try {
        auto target=uniquePath(output); fs::create_directories(target.parent_path());
        auto ext=lower(target.extension().wstring());
        static const BitInOutFormat ZstdOut{0x0e,L".zst",BitCompressionMethod::Copy,FormatFeatures::CompressionLevel};
        const BitInOutFormat& format=ext==L".zip"?BitFormat::Zip:ext==L".zst"?ZstdOut:BitFormat::SevenZip;
        BitFileCompressor compressor(library_,format);
        auto level=compressOptions.level==0?BitCompressionLevel::None
            :compressOptions.level<=2?BitCompressionLevel::Fastest
            :compressOptions.level<=4?BitCompressionLevel::Fast
            :compressOptions.level<=6?BitCompressionLevel::Normal
            :compressOptions.level<=8?BitCompressionLevel::Max
            :BitCompressionLevel::Ultra;
        compressor.setCompressionLevel(level);
        if(format==BitFormat::SevenZip){
            compressor.setSolidMode(compressOptions.solid);
            if(!compressOptions.method.empty()){
                auto m=lower(compressOptions.method);
                if(m==L"zstd")compressor.setFormatProperty(L"0",L"zstd");
                else if(m==L"lzma2")compressor.setCompressionMethod(BitCompressionMethod::Lzma2);
                else if(m==L"store"||m==L"copy")compressor.setCompressionMethod(BitCompressionMethod::Copy);
            }
        }else if(format==BitFormat::Zip&&!compressOptions.method.empty()){
            auto m=lower(compressOptions.method);
            if(m==L"store"||m==L"copy")compressor.setCompressionMethod(BitCompressionMethod::Copy);
            else if(m==L"deflate")compressor.setCompressionMethod(BitCompressionMethod::Deflate);
            else if(m==L"zstd")compressor.setFormatProperty(L"m",L"zstd");
        }
        if(format!=ZstdOut)compressor.setPassword(password,format==BitFormat::SevenZip);
        if(format==BitFormat::Zip&&!password.empty())compressor.setFormatProperty(L"em",L"AES256");
        compressor.setThreadsCount(compressOptions.threads);
        setCallbacks(compressor,progress,L"创建压缩包");
        std::vector<std::wstring> paths; for(const auto& p:files) paths.push_back(fs::absolute(p).wstring());
        result.output=target;if(outputReady)outputReady(target);
        compressor.compress(paths,target.wstring());
        result.ok=true;result.output=target;result.note=L"压缩完成";result.bytes=fs::file_size(target);result.archives=1;
    } catch(const std::exception& e) {result.note=errorText(e);if(isCancelled(e))result.status=L"cancelled";}
    return result;
}
bool recycleFiles(const std::vector<fs::path>& files,const Progress& progress) {
    IFileOperation* op=nullptr;
    if(FAILED(CoCreateInstance(CLSID_FileOperation,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&op)))) return false;
    if(FAILED(op->SetOperationFlags(FOF_ALLOWUNDO|FOFX_RECYCLEONDELETE|FOF_NO_CONNECTED_ELEMENTS|FOFX_EARLYFAILURE|FOF_WANTNUKEWARNING|FOF_NOCONFIRMATION|FOF_SILENT|FOF_NOERRORUI))){op->Release();return false;}
    bool ok=true;
    for(const auto& file:files) {
        if(progress&&!progress(L"准备回收原包",0,files.size(),ProgressUnit::Items)){ok=false;break;}
        IShellItem* item=nullptr;
        if(FAILED(SHCreateItemFromParsingName(file.c_str(),nullptr,IID_PPV_ARGS(&item)))) {ok=false;break;}
        auto hr=op->DeleteItem(item,nullptr); item->Release();
        if(FAILED(hr)) {ok=false;break;}
    }
    if(ok&&progress&&!progress(L"原包移入回收站",0,files.size(),ProgressUnit::Items))ok=false;
    if(ok) {BOOL aborted=FALSE;ok=SUCCEEDED(op->PerformOperations())&&SUCCEEDED(op->GetAnyOperationsAborted(&aborted))&&!aborted;}
    op->Release();return ok;
}
}
