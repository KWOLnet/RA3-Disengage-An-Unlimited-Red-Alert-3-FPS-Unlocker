#pragma once
namespace patch_target {
inline constexpr char section[8]=".ra3fps", jumps[8]=".ra3jmp";
inline constexpr char dll[]="RA3Frame112.dll", lowerDll[]="ra3frame112.dll";
inline constexpr wchar_t marker[]=L"RA3Frame112.patcher-owner";
inline constexpr char owner[]="RA3FramePatcher-owned-helper-v1\n";
inline constexpr wchar_t lock[]=L"Local\\RA3FramePatcher112-FileTransaction";
inline constexpr wchar_t extension[]=L".game", title[]=L"RA3 高帧率补丁";
inline constexpr wchar_t filter[]=L"RA3 游戏文件 (*.game)\0*.game\0\0";
inline constexpr wchar_t selectFile[]=L"请选择扩展名为 .game 的游戏文件。";
inline constexpr wchar_t ready[]=L"已选择 .game 文件，可以尝试应用补丁。";
inline constexpr wchar_t incompatible[]=L"此 .game 的引擎代码位置与当前帧率补丁不兼容。";
}
