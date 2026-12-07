#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Bytes = std::vector<BYTE>;
using Hash = std::array<BYTE,32>;
struct Error { std::wstring message; };

[[noreturn]] static void fail(const std::wstring& action, DWORD code=GetLastError()) {
    wchar_t reason[512]{};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM|FORMAT_MESSAGE_IGNORE_INSERTS,nullptr,code,0,reason,512,nullptr);
    std::wstring msg=action+L"  "+reason;
    if (code==ERROR_ACCESS_DENIED) msg+=L"请确认文件夹可写。如游戏安装在受保护目录，可用管理员身份重新运行。";
    if (code==ERROR_SHARING_VIOLATION || code==ERROR_USER_MAPPED_FILE) msg+=L"请退出使用该文件的游戏后重试。";
    throw Error{msg};
}
struct Handle {
    HANDLE h;
    explicit Handle(HANDLE value):h(value) {}
    Handle(const Handle&)=delete;
    ~Handle(){ if (h && h!=INVALID_HANDLE_VALUE) CloseHandle(h); }
};
static Bytes resource(int id) {
    HRSRC r=FindResourceW(nullptr,MAKEINTRESOURCEW(id),RT_RCDATA);
    if (!r) fail(L"读取内置补丁失败。");
    auto p=static_cast<const BYTE*>(LockResource(LoadResource(nullptr,r)));
    if (!p) fail(L"加载内置补丁失败。");
    return Bytes(p,p+SizeofResource(nullptr,r));
}
static Hash digest(const Bytes& bytes) {
    BCRYPT_ALG_HANDLE algorithm{};
    BCRYPT_HASH_HANDLE hash{};
    Hash result{};
    NTSTATUS status=BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,0);
    if (status>=0) status=BCryptCreateHash(algorithm,&hash,nullptr,0,nullptr,0,0);
    if (status>=0) status=BCryptHashData(hash,const_cast<BYTE*>(bytes.data()),static_cast<ULONG>(bytes.size()),0);
    if (status>=0) status=BCryptFinishHash(hash,result.data(),static_cast<ULONG>(result.size()),0);
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm,0);
    if (status<0) throw Error{};
    return result;
}
static bool existsAt(const fs::path& path) {
    if (GetFileAttributesW(path.c_str())!=INVALID_FILE_ATTRIBUTES) return true;
    const DWORD e=GetLastError();
    if (e==ERROR_FILE_NOT_FOUND || e==ERROR_PATH_NOT_FOUND) return false;
    fail(L"无法检查文件 "+path.filename().wstring(),e);
}
static Bytes readFile(const fs::path& path,size_t limit) {
    Handle f(CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr));
    if (f.h==INVALID_HANDLE_VALUE) fail(L"无法读取 "+path.filename().wstring());
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(f.h,&length)) fail(L"读取文件大小失败。");
    if (length.QuadPart<0 || static_cast<unsigned long long>(length.QuadPart)>limit)
        throw Error{L"文件大小超出 32 位工具的处理范围。"};
    Bytes data(static_cast<size_t>(length.QuadPart));
    DWORD n=0;
    if (!ReadFile(f.h,data.data(),static_cast<DWORD>(data.size()),&n,nullptr) || n!=data.size())
        fail(L"未能完整读取文件。");
    return data;
}
struct Temp {
    fs::path name;
    ~Temp(){ if (!name.empty()) DeleteFileW(name.c_str()); }
};
static void publish(const fs::path& dest,const Bytes& bytes,bool replace) {
    Temp temp;
    HANDLE h=INVALID_HANDLE_VALUE;
    for (int i=0;i<32;++i) {
        auto candidate=dest.parent_path()/(L".ra3fps-"+std::to_wstring(GetCurrentProcessId())+
                 L"-"+std::to_wstring(GetTickCount64())+L"-"+std::to_wstring(i)+L".tmp");
        h=CreateFileW(candidate.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (h!=INVALID_HANDLE_VALUE){temp.name=candidate;break;}
        if (GetLastError()!=ERROR_FILE_EXISTS) fail(L"无法在游戏目录创建临时文件。");
    }
    if (h==INVALID_HANDLE_VALUE) throw Error{};
    {
        Handle f(h);DWORD n=0;
        if (!WriteFile(f.h,bytes.data(),static_cast<DWORD>(bytes.size()),&n,nullptr) || n!=bytes.size() || !FlushFileBuffers(f.h))
            fail(L"临时文件写入失败。");
    }
    if (readFile(temp.name,bytes.size())!=bytes) throw Error{};
    if (replace) {
        if (!ReplaceFileW(dest.c_str(),temp.name.c_str(),nullptr,0,nullptr,nullptr)) fail(L"无法替换 "+dest.filename().wstring());
    } else if (!MoveFileExW(temp.name.c_str(),dest.c_str(),MOVEFILE_WRITE_THROUGH)) fail(L"无法放置 "+dest.filename().wstring());
    temp.name.clear();
}

#include "game_image.h"
// Only previously shipped helpers with this target's hook ABI can be upgraded.
struct PreviousHelper {size_t size;Hash hash;};
static constexpr PreviousHelper knownHelpers[]={
    // Also recognize the distributed 1.4 helper when this source is rebuilt.
    {2267648,{0xb1,0xba,0xc8,0x14,0x97,0x9c,0xa6,0x3c,0x74,0x8f,0x75,0x9d,0x66,0x92,0x56,0xa4,
              0x16,0xf6,0xfa,0x73,0xd0,0xef,0x1d,0x68,0x75,0x96,0x92,0xb3,0xa4,0xdd,0xe5,0x5d}},
    {2264576,{0x1e,0x46,0x7c,0x4f,0x8a,0xf7,0xc0,0xcf,0xad,0xdd,0xfb,0x95,0xa6,0x0a,0x39,0x8d,
             0x32,0x6f,0x7a,0x22,0xb2,0x82,0x58,0x0c,0x6b,0x95,0xb0,0x0d,0xb4,0x95,0x24,0x83}},
    {2264064,{0x67,0x34,0xc7,0xa6,0x9f,0xa1,0x69,0x3b,0xcb,0xcf,0x06,0x51,0xd9,0xe6,0xcf,0x9b,
             0xde,0x7d,0xb8,0xa6,0x01,0x23,0x29,0x9b,0x82,0x13,0x0c,0x30,0xe2,0xf1,0x54,0xcb}},
    {2253312,{0x60,0xa0,0x38,0x0c,0x82,0x73,0xf8,0x8b,0xb3,0x8c,0x48,0x6f,0xc8,0x7f,0x78,0x2b,
             0x5b,0x63,0x84,0x18,0x9f,0x54,0xaa,0x39,0x07,0x15,0x1f,0x66,0x3a,0xa5,0xb6,0x09}},
    {2251776,{0xc3,0x63,0x78,0xa6,0xc4,0x80,0x6d,0x4a,0x01,0xd7,0x95,0x38,0x57,0xd9,0xfa,0x93,
              0xc0,0x1f,0x0b,0x6e,0x4e,0xd0,0x85,0xa4,0x28,0xef,0x01,0x3f,0x21,0x25,0xe7,0x18}},
    {2249216,{0x88,0x8e,0xe3,0xe1,0x3d,0xe8,0x40,0xec,0x3d,0x7a,0x00,0xda,0x01,0x43,0x85,0xbe,
              0xff,0x2f,0x74,0xcf,0x24,0xcb,0xc8,0x7f,0x1b,0xbf,0x8f,0xcc,0x6d,0x23,0x97,0x6f}},
    {2246144,{0xe7,0x0b,0x3c,0x15,0x9b,0x08,0x3a,0xc7,0x9d,0x6a,0x71,0x9d,0x88,0x57,0xb9,0x3f,
              0x64,0xbd,0x88,0xa5,0x2f,0x43,0x5b,0x7b,0x0a,0xa2,0x24,0x82,0x2f,0xf3,0x34,0x13}},
    {2246656,{0xa2,0x70,0xcc,0x2a,0x5d,0x67,0x72,0x3f,0xfb,0x7c,0x46,0x44,0x5a,0xfc,0xaa,0x48,
              0xc8,0x5d,0x79,0xa3,0xf0,0xd6,0x8d,0xac,0x38,0xa1,0xd3,0xbe,0xce,0x41,0x0f,0x8d}}
};
static Bytes ownershipMarker(const Hash& hash) {
    const std::string tag=patch_target::owner;
    Bytes marker(tag.begin(),tag.end());
    marker.insert(marker.end(),hash.begin(),hash.end());
    return marker;
}
static bool isPreviousHelper(const fs::path& path) {
    std::error_code ec;
    const auto size=fs::file_size(path,ec);
    if(ec) return false;
    for(const auto& known:knownHelpers)
        if(size==known.size && digest(readFile(path,known.size))==known.hash) return true;
    return false;
}
struct Bundle {
    game_image::Recipe recipe{resource(201)};
    game_image::Recipe previousRa3{resource(203)};
    Bytes restore(const Bytes& input,unsigned& limit,bool& legacy) const {
        legacy=false;
        try {return recipe.restore(input,&limit);}
        catch(const Error&) {legacy=true;return previousRa3.restore(input,&limit);}
    }
    Bytes dll=resource(202),marker=ownershipMarker(recipe.dllHash);
    Bundle() {
        if (digest(dll)!=recipe.dllHash) throw Error{L"内置补丁校验失败。"};
    }
};
static Bundle& bundle(){static Bundle b;return b;}
static void checkPath(const fs::path& p) {
    if (_wcsicmp(p.extension().c_str(),patch_target::extension)!=0) throw Error{patch_target::selectFile};
}
static bool isRunning(const fs::path& path) {
    Handle list(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0));
    PROCESSENTRY32W e{};e.dwSize=sizeof(e);
    if (list.h==INVALID_HANDLE_VALUE || !Process32FirstW(list.h,&e)) return false;
    do {
        if (_wcsicmp(e.szExeFile,path.filename().c_str())!=0) continue;
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,e.th32ProcessID));
        wchar_t name[32768];DWORD size=32768;
        if (process.h && QueryFullProcessImageNameW(process.h,0,name,&size)) {
            std::error_code ec;
            if (fs::equivalent(path,fs::path(name),ec)) return true;
        }
    } while (Process32NextW(list.h,&e));
    return false;
}
static bool isExact(const fs::path& path,const Bytes& expected) {
    if (!existsAt(path)) return false;
    std::error_code ec;
    return fs::file_size(path,ec)==expected.size() && !ec && readFile(path,expected.size())==expected;
}
static bool isPreviousMarker(const fs::path& path) {
    for(const auto& known:knownHelpers)
        if(isExact(path,ownershipMarker(known.hash))) return true;
    return false;
}
static bool anotherConsumer(const fs::path& target,const fs::path& dll) {
    // Also retain the common helper for side-by-side .fps.exe installations.
    const std::string needle=patch_target::lowerDll;
    wchar_t self[32768]{};GetModuleFileNameW(nullptr,self,32768);
    for (const auto& entry:fs::directory_iterator(target.parent_path())) {
        const auto& path=entry.path();const auto ext=path.extension().wstring();
        if (_wcsicmp(ext.c_str(),patch_target::extension) && _wcsicmp(ext.c_str(),L".exe") && _wcsicmp(ext.c_str(),L".dll")) continue;
        if (fs::equivalent(path,target) || fs::equivalent(path,dll) || fs::equivalent(path,self)) continue;
        std::ifstream in(path,std::ios::binary);
        if (!in) return true;
        char block[32768];std::string carry;
        while (in.read(block,sizeof(block)) || in.gcount()) {
            carry.append(block,static_cast<size_t>(in.gcount()));
            for (char& c:carry) if (c>='A' && c<='Z') c=char(c+('a'-'A'));
            if (carry.find(needle)!=std::string::npos) return true;
            if (carry.size()>=needle.size()) carry.erase(0,carry.size()-needle.size()+1);
        }
        if (in.bad()) return true;
    }
    return false;
}
struct Lock {
    Handle mutex{CreateMutexW(nullptr,FALSE,patch_target::lock)};
    Lock(){
        if (!mutex.h) fail(L"无法锁定补丁操作。");
        const DWORD r=WaitForSingleObject(mutex.h,0);
        if (r!=WAIT_OBJECT_0 && r!=WAIT_ABANDONED) throw Error{};
    }
    ~Lock(){ReleaseMutex(mutex.h);}
};
static void apply(const fs::path& target,bool patch,std::optional<unsigned> requestedLimit=std::nullopt) {
    checkPath(target);Lock lock;auto& b=bundle();
    const auto dll=target.parent_path()/patch_target::dll;
    const auto marker=target.parent_path()/patch_target::marker;
    const Bytes source=readFile(target,UINT32_MAX);
    const game_image::Image image(source);
    const bool wasPatched=image.hasPatch(source);
    unsigned savedLimit=0;
    Bytes replacement;
    bool legacy=false;
    if (wasPatched) replacement=b.restore(source,savedLimit,legacy);
    else if (!patch) b.recipe.validate(image,source);
    const unsigned fps=requestedLimit.value_or(savedLimit);
    const bool change=patch!=wasPatched || (patch && (legacy || fps!=savedLimit));
    if (change && isRunning(target)) throw Error{L"此游戏文件正在运行，请先退出游戏。"};
    if (change && patch) replacement=b.recipe.patch(wasPatched?replacement:source,fps);
    bool addedDll=false,addedMarker=false;
    try {
        if (patch) {
            if (!existsAt(dll)) {
                publish(dll,b.dll,false);addedDll=true;
                if (!existsAt(marker)){publish(marker,b.marker,false);addedMarker=true;}
            } else if (!isExact(dll,b.dll)) {
                if (!isPreviousHelper(dll)) throw Error{};
                if (isRunning(target)) throw Error{L"此游戏文件正在运行，请先退出游戏。"};
                publish(dll,b.dll,true);
            }
            if (isPreviousMarker(marker)) publish(marker,b.marker,true);
        }
        if (change) {
            if (readFile(target,UINT32_MAX)!=source) throw Error{};
            publish(target,replacement,true);
        }
    } catch (...) {
        if (!wasPatched && addedMarker) DeleteFileW(marker.c_str());
        if (!wasPatched && addedDll) DeleteFileW(dll.c_str());
        throw;
    }
    if (patch) return;
    try {
        if (isExact(marker,b.marker) || isPreviousMarker(marker)) {
            if (isExact(dll,b.dll) || isPreviousHelper(dll)) {
                if (anotherConsumer(target,dll) || !DeleteFileW(dll.c_str())) return;
            }
            DeleteFileW(marker.c_str());
        }
    } catch (...) {
        // Restoring the game succeeded. Auxiliary file cleanup is best effort.
    }
}
static fs::path chosen;
static unsigned storedLimit;
static bool needsPatch;
static unsigned selectedLimit(HWND w) {
    const auto index=SendDlgItemMessageW(w,1006,CB_GETCURSEL,0,0);
    return index>=0 && index<static_cast<int>(std::size(frame_limit::choices)) ? frame_limit::choices[index] : 0;
}
static void showLimit(HWND w,unsigned fps) {
    const auto& choices=frame_limit::choices;
    const auto index=std::find(std::begin(choices),std::end(choices),fps)-std::begin(choices);
    SendDlgItemMessageW(w,1006,CB_SETCURSEL,index,0);
}
static void refresh(HWND w) {
    storedLimit=0;needsPatch=false;
    showLimit(w,0);EnableWindow(GetDlgItem(w,1006),FALSE);
    EnableWindow(GetDlgItem(w,1004),FALSE);EnableWindow(GetDlgItem(w,1005),FALSE);
    SetDlgItemTextW(w,1001,chosen.c_str()); if (chosen.empty()) return;
    std::wstring status;
    try {
        checkPath(chosen);
        const auto input=readFile(chosen,UINT32_MAX);
        needsPatch=true;
        EnableWindow(GetDlgItem(w,1006),TRUE);
        bool patched=false;
        try { patched=game_image::Image(input).hasPatch(input); }
        catch (const Error&) { /* Any readable .game can be submitted to Patch. */ }
        if (patched) {
            bool legacy=false;
            bundle().restore(input,storedLimit,legacy);
            showLimit(w,storedLimit);
            needsPatch=legacy;
            status=L"已识别高帧率补丁版，可还原原版。";EnableWindow(GetDlgItem(w,1005),TRUE);
            if(legacy) status=L"已识别旧版补丁，可更新或还原。";
            const auto helper=chosen.parent_path()/patch_target::dll;
            if (!isExact(helper,bundle().dll)) {
                status=isPreviousHelper(helper) ? L"已识别旧版补丁，可更新或还原。" : L"补丁已应用，但DLL异常";
                needsPatch=true;
            }
        } else {
            status=patch_target::ready;
        }
    } catch (const Error& e) {status=e.message;}
    EnableWindow(GetDlgItem(w,1004),needsPatch);
    SetDlgItemTextW(w,1003,status.c_str());
}
static INT_PTR CALLBACK dialog(HWND w,UINT msg,WPARAM wp,LPARAM) {
    try {
        if (msg==WM_INITDIALOG){
            for (unsigned fps:frame_limit::choices) {
                const auto label=fps?std::to_wstring(fps):L"不限制";
                SendDlgItemMessageW(w,1006,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(label.c_str()));
            }
            refresh(w);return TRUE;
        }
        if (msg==WM_CLOSE || (msg==WM_COMMAND && LOWORD(wp)==IDCANCEL)){EndDialog(w,0);return TRUE;}
        if (msg!=WM_COMMAND) return FALSE;
        if (LOWORD(wp)==1006 && HIWORD(wp)==CBN_SELCHANGE) {
            EnableWindow(GetDlgItem(w,1004),needsPatch || selectedLimit(w)!=storedLimit);
            return TRUE;
        }
        if (LOWORD(wp)==1002) {
            wchar_t path[32768]{};OPENFILENAMEW ofn{sizeof(ofn)};
            ofn.hwndOwner=w;ofn.lpstrFile=path;ofn.nMaxFile=32768;
            ofn.lpstrFilter=patch_target::filter;
            ofn.Flags=OFN_FILEMUSTEXIST|OFN_PATHMUSTEXIST|OFN_NOCHANGEDIR|OFN_EXPLORER;
            if (GetOpenFileNameW(&ofn)){chosen=path;refresh(w);}
            return TRUE;
        }
        if (LOWORD(wp)==1004 || LOWORD(wp)==1005) {
            apply(chosen,LOWORD(wp)==1004,selectedLimit(w));refresh(w);return TRUE;
        }
    } catch (const Error& e){
        if (!e.message.empty()) MessageBoxW(w,e.message.c_str(),patch_target::title,MB_OK|MB_ICONWARNING);
        refresh(w);
    }
      catch (const std::exception&){MessageBoxW(w,L"文件操作失败，请检查路径、权限和可用空间。",patch_target::title,MB_OK|MB_ICONWARNING);}
    return FALSE;
}
static void output(DWORD stream,const std::wstring& message) {
    const auto s=message+L"\r\n";const HANDLE h=GetStdHandle(stream);DWORD n=0,mode=0;
    if (!h || h==INVALID_HANDLE_VALUE) return;
    if (GetConsoleMode(h,&mode)){WriteConsoleW(h,s.data(),static_cast<DWORD>(s.size()),&n,nullptr);return;}
    int len=WideCharToMultiByte(CP_UTF8,0,s.c_str(),static_cast<int>(s.size()),nullptr,0,nullptr,nullptr);
    std::string utf8(len,'\0');WideCharToMultiByte(CP_UTF8,0,s.data(),static_cast<int>(s.size()),utf8.data(),len,nullptr,nullptr);
    WriteFile(h,utf8.data(),len,&n,nullptr);
}
int WINAPI wWinMain(HINSTANCE instance,HINSTANCE,PWSTR,int) {
    int argc=0;wchar_t** argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    if (!argv) return 2;
    std::vector<std::wstring> args(argv+1,argv+argc);LocalFree(argv);
    try {
        if (args.size()==2 && (args[0]==L"--patch" || args[0]==L"--depatch")) {
            apply(fs::absolute(args[1]),args[0]==L"--patch");return 0;
        }
        if (args.size()>1) return 2;
        if (args.size()==1) chosen=fs::absolute(args[0]);
        return DialogBoxParamW(instance,MAKEINTRESOURCEW(101),nullptr,dialog,0)==-1?2:0;
    } catch (const Error& e){
        if (!e.message.empty()) output(STD_ERROR_HANDLE,e.message);
        return 1;
    }
      catch (const std::exception&){output(STD_ERROR_HANDLE,L"文件操作失败。");return 1;}
}
