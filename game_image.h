#pragma once
#include "frame_limit.h"
#include <patch_target.h>
// PE32 layout and the RA3-specific patch recipe. All hook locations are RVAs.
namespace game_image {
using U=std::uint32_t;
constexpr U read=IMAGE_SCN_MEM_READ, write=IMAGE_SCN_MEM_WRITE, execute=IMAGE_SCN_MEM_EXECUTE;
inline void require(bool condition,const wchar_t* reason) {if (!condition) throw Error{reason};}
constexpr auto malformed=L"无法解析所选文件的 32 位游戏程序结构。";
constexpr auto incompatible=patch_target::incompatible;
constexpr auto invalidPatch=L"已安装的补丁数据不完整，无法还原。";
constexpr auto invalidRecipe=L"内置补丁数据无效。";
inline U plus(U a,U b) {
    require(b<=UINT32_MAX-a,malformed);
    return a+b;
}
inline bool fits(size_t offset,size_t length,size_t size) {return offset<=size && length<=size-offset;}
inline bool powerOfTwo(U n) {return n && !(n&(n-1));}
inline U align(U n,U unit) {return plus(n,(0u-n)&(unit-1));}
template<class T> T get(const Bytes& b,size_t at) {
    require(fits(at,sizeof(T),b.size()),malformed);
    T t;std::memcpy(&t,b.data()+at,sizeof(t));return t;
}
template<class T> void put(Bytes& b,size_t at,const T& t) {
    require(fits(at,sizeof(t),b.size()),malformed);
    std::memcpy(b.data()+at,&t,sizeof(t));
}
inline bool atBytes(const Bytes& b,size_t off,const Bytes& expected) {
    return fits(off,expected.size(),b.size()) && std::equal(expected.begin(),expected.end(),b.begin()+off);
}
inline bool zeros(const Bytes& b,size_t off,size_t n) {
    return fits(off,n,b.size()) && std::all_of(b.begin()+off,b.begin()+off+n,[](BYTE x){return x==0;});
}
struct Section {
    U header,va,vs,raw,rs,flags;
    // Raw sizes include file padding. Only the virtual extent owns RVAs.
    U virtualSize() const {return vs ? vs : rs;}
    bool named(const Bytes& b,const char (&name)[8]) const {return std::memcmp(b.data()+header,name,8)==0;}
};
constexpr auto& patchName=patch_target::section;
constexpr auto& jumpName=patch_target::jumps;
inline void addSection(Bytes& b,U header,const char (&name)[8],U va,U vs,U raw,U rs,U flags) {
    std::memcpy(b.data()+header,name,8);
    put(b,header+8,vs);put(b,header+12,va);put(b,header+16,rs);put(b,header+20,raw);put(b,header+36,flags);
}
struct Image {
    U pe,opt,table,base,fileAlign,sectionAlign,headers,imageSize;
    std::vector<Section> sections;
    explicit Image(const Bytes& b) {
        require(b.size()<=UINT32_MAX && get<WORD>(b,0)==IMAGE_DOS_SIGNATURE,malformed);
        pe=get<U>(b,0x3c);
        require(fits(pe,24,b.size()) && get<U>(b,pe)==IMAGE_NT_SIGNATURE &&
                get<WORD>(b,pe+4)==IMAGE_FILE_MACHINE_I386,malformed);
        const auto count=get<WORD>(b,pe+6), optionalSize=get<WORD>(b,pe+20);
        opt=pe+24;
        require(count && count<=96 && optionalSize>=112 && fits(opt,optionalSize,b.size()) &&
                get<WORD>(b,opt)==IMAGE_NT_OPTIONAL_HDR32_MAGIC && get<U>(b,opt+92)>=2,malformed);
        require(!(get<WORD>(b,pe+22)&IMAGE_FILE_DLL),malformed);
        base=get<U>(b,opt+28);sectionAlign=get<U>(b,opt+32);fileAlign=get<U>(b,opt+36);
        headers=get<U>(b,opt+60);imageSize=get<U>(b,opt+56);table=opt+optionalSize;
        require(powerOfTwo(fileAlign) && powerOfTwo(sectionAlign) && sectionAlign>=fileAlign &&
                fits(table,count*40,headers) && headers<=b.size(),malformed);
        U vend=align(headers,sectionAlign);
        for (U i=0;i<count;++i) {
            const U h=table+i*40;
            Section s{h,get<U>(b,h+12),get<U>(b,h+8),get<U>(b,h+20),get<U>(b,h+16),get<U>(b,h+36)};
            require(s.va%sectionAlign==0 && s.va>=vend &&
                    (!s.rs || (s.raw>=headers && s.raw%fileAlign==0 && fits(s.raw,s.rs,b.size()))),malformed);
            for (const auto& p:sections)
                require(!s.rs || !p.rs || s.raw>=plus(p.raw,p.rs) || p.raw>=plus(s.raw,s.rs),malformed);
            vend=align(plus(s.va,s.virtualSize()),sectionAlign);
            sections.push_back(s);
        }
        require(imageSize>=vend && imageSize%sectionAlign==0,malformed);
    }
    const Section& containing(U rva,U n) const {
        for (const auto& s:sections)
            if(rva>=s.va && fits(rva-s.va,n,s.virtualSize())) return s;
        throw Error{incompatible};
    }
    U offset(U rva,U n) const {
        const auto& s=containing(rva,n);
        require(fits(rva-s.va,n,s.rs),incompatible);
        return plus(s.raw,rva-s.va);
    }
    bool hasPatch(const Bytes& b) const {
        return std::any_of(sections.begin(),sections.end(),[&](const Section& s){return s.named(b,patchName);});
    }
};
struct Reader {
    const Bytes& b;size_t pos=0;
    const BYTE* take(size_t n) {
        require(fits(pos,n,b.size()),invalidRecipe);
        const auto p=b.data()+pos;pos+=n;return p;
    }
    U word(){U v;std::memcpy(&v,take(4),4);return v;}
    Bytes bytes(U n){const BYTE* p=take(n);return Bytes(p,p+n);}
};
struct Site {U rva,operand,index;bool absolute;Bytes old,replacement;};
struct Anchor {U rva,flags;Bytes bytes;};
struct LiteralEdit {U rva;Bytes original,replacement;};
struct EditUndo {char tag[8];U changed,inverse;};
static_assert(sizeof(EditUndo)==16);
constexpr char editUndoTag[8]="KWEDIT1";
// The older installer emitted the same canonical import section with zero padding.
// Store non-default input fields only when a different file needs them for undo.
struct Saved {
    U fileSize,imageSize,checksum,imports,importsSize,textSize;
};
static_assert(sizeof(Saved)==24);
constexpr char undoTag[8]="R3UNDO2";
struct Recipe {
    Hash dllHash{};
    U base{};
    Saved defaults{};
    std::vector<std::string> names;
    std::vector<Site> sites;
    std::vector<Anchor> anchors;
    std::vector<LiteralEdit> edits;
    explicit Recipe(const Bytes& bytes) {
        Reader r{bytes};
        require(!std::memcmp(r.take(4),"R3P2",4),invalidRecipe);
        std::memcpy(dllHash.data(),r.take(32),32);
        base=r.word();std::memcpy(&defaults,r.take(sizeof(Saved)),sizeof(Saved));
        const U namesCount=r.word(),siteCount=r.word(),anchorCount=r.word();
        require(namesCount && namesCount<256 && siteCount && siteCount<1024 && anchorCount<4096,invalidRecipe);
        for (U i=0;i<namesCount;++i) {
            const auto name=r.bytes(r.word());
            require(!name.empty(),invalidRecipe);names.emplace_back(name.begin(),name.end());
        }
        for (U i=0;i<siteCount;++i) {
            const U addr=r.word(),len=r.word(),operand=r.word(),index=r.word(),absolute=r.word();
            require(index<names.size() && fits(operand,4,len),invalidRecipe);
            sites.push_back({addr,operand,index,absolute!=0,r.bytes(len),r.bytes(len)});
        }
        for (U i=0;i<anchorCount;++i) {
            const U addr=r.word(),flags=r.word();anchors.push_back({addr,flags,r.bytes(r.word())});
        }
        if (r.pos<bytes.size()) {
            require(!std::memcmp(r.take(4),"EDT1",4),invalidRecipe);
            const U count=r.word();
            require(count && count<=32,invalidRecipe);
            for (U i=0;i<count;++i) {
                const U addr=r.word(),len=r.word();
                require(len>0,invalidRecipe);
                edits.push_back({addr,r.bytes(len),r.bytes(len)});
            }
        }
        require(r.pos==bytes.size(),invalidRecipe);
    }
    void validate(const Image& img,const Bytes& b) const {
        const bool hasRelocations=!(get<WORD>(b,img.pe+22)&IMAGE_FILE_RELOCS_STRIPPED) &&
            get<WORD>(b,img.pe+20)>=144 && get<U>(b,img.opt+92)>IMAGE_DIRECTORY_ENTRY_BASERELOC &&
            get<U>(b,img.opt+136) && get<U>(b,img.opt+140);
        require(img.base==base && !(hasRelocations &&
                (get<WORD>(b,img.opt+70)&IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE)),incompatible);
        for (const auto& a:anchors) {
            const U n=static_cast<U>(a.bytes.size());
            const auto& s=img.containing(a.rva,std::max(1u,n));
            require((s.flags&a.flags)==a.flags && (!n || atBytes(b,img.offset(a.rva,n),a.bytes)),incompatible);
        }
        for (const auto& s:sites)
            require(atBytes(b,img.offset(s.rva,static_cast<U>(s.old.size())),s.old),incompatible);
    }
    Bytes imports(const Image& img,const Bytes& b,const Saved& saved,U va,U& directorySize,U& iat) const {
        Bytes blob;
        U pos=0;
        for (;;) {
            require(fits(pos,20,saved.importsSize),malformed);
            const U offset=img.offset(plus(saved.imports,pos),20);
            if (zeros(b,offset,20)) break;
            const U name=get<U>(b,offset+12),firstThunk=get<U>(b,offset+16);
            require(name && firstThunk,malformed);
            const U nameOffset=img.offset(name,1);
            const auto& sec=img.containing(name,1);
            const auto remaining=sec.rs-(name-sec.va);
            require(std::memchr(b.data()+nameOffset,0,remaining)!=nullptr,malformed);
            require(_stricmp(reinterpret_cast<const char*>(b.data()+nameOffset),patch_target::dll)!=0,invalidPatch);
            img.offset(firstThunk,4);
            blob.insert(blob.end(),b.begin()+offset,b.begin()+offset+20);
            pos=plus(pos,20);
        }
        const U descriptor=pos;
        directorySize=plus(descriptor,40);blob.resize(directorySize);
        auto append=[&](const Bytes& data,U alignment) {
            const U start=align(static_cast<U>(blob.size()),alignment);
            plus(va,plus(start,static_cast<U>(data.size())));
            blob.resize(start);blob.insert(blob.end(),data.begin(),data.end());return va+start;
        };
        const std::string dll=patch_target::dll;
        Bytes filename(dll.begin(),dll.end());filename.push_back(0);
        const U dllName=append(filename,1);
        Bytes thunks((names.size()+1)*4);
        for (size_t i=0;i<names.size();++i) {
            Bytes item(2);item.insert(item.end(),names[i].begin(),names[i].end());item.push_back(0);
            put(thunks,i*4,append(item,2));
        }
        const U lookup=append(thunks,4);iat=append(thunks,4);
        put(blob,descriptor,lookup);put(blob,descriptor+12,dllName);put(blob,descriptor+16,iat);
        return blob;
    }
    Bytes patch(const Bytes& input,unsigned fps=0,bool includeEdits=true) const {
        require(frame_limit::supported(fps),invalidPatch);
        Image img(input);require(!img.hasPatch(input),invalidPatch);validate(img,input);
        const auto& text=img.containing(sites.front().rva,1);
        require((text.flags&execute)!=0,incompatible);
        const U h=img.table+static_cast<U>(img.sections.size())*40;
        Saved saved{static_cast<U>(input.size()),img.imageSize,get<U>(input,img.opt+64),
                    get<U>(input,img.opt+104),get<U>(input,img.opt+108),text.vs};
        const U stubBytes=static_cast<U>(names.size())*6;
        const U textEnd=align(text.vs,16);
        const bool inText=fits(textEnd,stubBytes,text.rs) && zeros(input,plus(text.raw,textEnd),stubBytes);
        const U newSections=inText?1:2;
        require(img.sections.size()+newSections<=96 && fits(h,40*newSections,img.headers) && zeros(input,h,40*newSections),
                L"此文件没有添加补丁节所需的空间。");
        require(!std::any_of(img.sections.begin(),img.sections.end(),
                [&](const Section& s){return s.named(input,jumpName);}),invalidPatch);
        const U firstRaw=align(saved.fileSize,img.fileAlign);
        const U jumpRawSize=inText?0:align(stubBytes,img.fileAlign);
        const U raw=plus(firstRaw,jumpRawSize),va=align(plus(img.imageSize,jumpRawSize),img.sectionAlign);
        const U stub=inText?plus(text.va,textEnd):img.imageSize;
        U directorySize,iat;
        auto blob=imports(img,input,saved,va,directorySize,iat);
        Bytes trampolines(stubBytes);
        for (U i=0;i<names.size();++i) {
            trampolines[i*6]=0xff;trampolines[i*6+1]=0x25;
            put(trampolines,i*6+2,plus(base,plus(iat,4*i)));
        }
        Bytes out=input;
        if (inText) {
            std::copy(trampolines.begin(),trampolines.end(),out.begin()+text.raw+textEnd);
            put(out,text.header+8,plus(textEnd,stubBytes));
        } else {
            // The loader writes resolved imports to .ra3fps. Keep those data
            // separate from executable jump instructions when .text has no room.
            out.resize(raw);
            std::copy(trampolines.begin(),trampolines.end(),out.begin()+firstRaw);
            addSection(out,h,jumpName,stub,stubBytes,firstRaw,jumpRawSize,IMAGE_SCN_CNT_CODE|read|execute);
        }
        if (std::memcmp(&saved,&defaults,sizeof(saved))!=0) {
            blob.insert(blob.end(),undoTag,undoTag+8);
            const BYTE* bytes=reinterpret_cast<const BYTE*>(&saved);
            blob.insert(blob.end(),bytes,bytes+sizeof(saved));
            for (size_t i=0;i<sizeof(saved);++i) blob.push_back(static_cast<BYTE>(~bytes[i]));
        }
        if (includeEdits && !edits.empty()) {
            EditUndo undo{};
            std::memcpy(undo.tag,editUndoTag,sizeof(undo.tag));
            for (size_t i=0;i<edits.size();++i) {
                const auto& edit=edits[i];
                const U off=img.offset(edit.rva,static_cast<U>(edit.original.size()));
                if (atBytes(input,off,edit.replacement)) continue;
                require(atBytes(input,off,edit.original),incompatible);
                undo.changed|=1u<<i;
                std::copy(edit.replacement.begin(),edit.replacement.end(),out.begin()+off);
            }
            undo.inverse=~undo.changed;
            const auto* bytes=reinterpret_cast<const BYTE*>(&undo);
            blob.insert(blob.end(),bytes,bytes+sizeof(undo));
        }
        if (fps) {
            frame_limit::Record record{};
            std::memcpy(record.signature,frame_limit::tag,sizeof(record.signature));
            record.fps=fps;record.inverse=~fps;
            const auto* start=reinterpret_cast<const BYTE*>(&record);
            blob.insert(blob.end(),start,start+sizeof(record));
        }
        const U size=static_cast<U>(blob.size()),rs=align(size,img.fileAlign);
        for (const auto& s:sites) {
            const U off=img.offset(s.rva,static_cast<U>(s.old.size()));
            std::copy(s.replacement.begin(),s.replacement.end(),out.begin()+off);
            const U entry=plus(stub,6*s.index);
            put(out,off+s.operand,s.absolute?plus(base,entry):entry-(s.rva+s.operand+4));
        }
        addSection(out,h+40*(newSections-1),patchName,va,size,raw,rs,IMAGE_SCN_CNT_INITIALIZED_DATA|read|write);
        put(out,img.pe+6,static_cast<WORD>(img.sections.size()+newSections));
        put(out,img.opt+56,align(plus(va,std::max(size,rs)),img.sectionAlign));
        put(out,img.opt+64,0u);put(out,img.opt+104,va);put(out,img.opt+108,directorySize);
        out.resize(plus(raw,rs));std::copy(blob.begin(),blob.end(),out.begin()+raw);
        return out;
    }
    Bytes restore(const Bytes& input,unsigned* savedLimit=nullptr,bool* needsEdits=nullptr) const {
        Image img(input);const auto& last=img.sections.back();
        require(last.named(input,patchName) && last.vs<=last.rs && last.vs>=56 &&
                plus(last.raw,last.rs)==input.size(),invalidPatch);
        Saved saved=defaults;
        const unsigned fps=frame_limit::read(input.data()+last.raw,last.vs);
        const size_t configSize=fps?sizeof(frame_limit::Record):0;
        size_t payloadSize=last.vs-configSize;
        EditUndo undo{};
        bool hasEdits=false;
        if (!edits.empty() && payloadSize>=sizeof(undo)) {
            undo=get<EditUndo>(input,static_cast<size_t>(last.raw)+payloadSize-sizeof(undo));
            hasEdits=std::memcmp(undo.tag,editUndoTag,sizeof(undo.tag))==0;
            if (hasEdits) {
                require(undo.inverse==~undo.changed &&
                        (static_cast<uint64_t>(undo.changed)>>edits.size())==0,invalidPatch);
                payloadSize-=sizeof(undo);
            }
        }
        require(payloadSize>=56,invalidPatch);
        const size_t footer=static_cast<size_t>(last.raw)+payloadSize-56;
        if (!std::memcmp(input.data()+footer,undoTag,8)) {
            for(size_t i=0;i<sizeof(Saved);++i)
                require((input[footer+8+i]^input[footer+8+sizeof(Saved)+i])==0xff,invalidPatch);
            saved=get<Saved>(input,footer+8);
        }
        const bool separate=img.sections.size()>=3 && img.sections[img.sections.size()-2].named(input,jumpName);
        const U newSections=separate?2:1;
        const auto& first=img.sections[img.sections.size()-newSections];
        require(saved.fileSize>=img.headers && align(saved.fileSize,img.fileAlign)==first.raw &&
                saved.imageSize==first.va,invalidPatch);
        Bytes out(input.begin(),input.begin()+saved.fileSize);
        const auto& text=img.containing(sites.front().rva,1);
        if (!separate) {
            const U start=align(saved.textSize,16),length=static_cast<U>(names.size())*6;
            require(plus(start,length)==text.vs && fits(plus(text.raw,start),length,out.size()),invalidPatch);
            std::fill_n(out.begin()+text.raw+start,length,BYTE{});
        }
        put(out,text.header+8,saved.textSize);
        for (const auto& site:sites) {
            const U off=img.offset(site.rva,static_cast<U>(site.old.size()));
            require(fits(off,site.old.size(),out.size()),invalidPatch);
            std::copy(site.old.begin(),site.old.end(),out.begin()+off);
        }
        if (hasEdits) {
            for (size_t i=0;i<edits.size();++i) {
                const auto& edit=edits[i];
                const U off=img.offset(edit.rva,static_cast<U>(edit.replacement.size()));
                require(atBytes(out,off,edit.replacement),invalidPatch);
                if (undo.changed&(1u<<i))
                    std::copy(edit.original.begin(),edit.original.end(),out.begin()+off);
            }
        }
        put(out,img.pe+6,static_cast<WORD>(img.sections.size()-newSections));
        std::fill_n(out.begin()+first.header,40*newSections,BYTE{});
        put(out,img.opt+56,saved.imageSize);put(out,img.opt+64,saved.checksum);
        put(out,img.opt+104,saved.imports);put(out,img.opt+108,saved.importsSize);
        // Validate the edited sites, stubs and imports before allowing any disk write.
        // This uses this file's own original bytes, including its overlay and resources.
        require(patch(out,fps,hasEdits)==input,invalidPatch);
        if (savedLimit) *savedLimit=fps;
        if (needsEdits) *needsEdits=!edits.empty() && !hasEdits;
        return out;
    }
};
}
