// LZMA helpers shared by the builder (buildcore.cpp) and the installer stub
// (stub.cpp): the x86 filter, and the packed uninstaller.
#pragma once
#include "common.h"
#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include "Bra.h"
#include "Lzma2Dec.h"

namespace sp {

// ---------------------------------------------------------------------------
// x86 filter (BCJ). CALL and JMP hold the distance to their target, so calls to
// the same function differ. The filter turns the distances into positions,
// which repeat, before LZMA2 sees the code; setup turns them back. It is
// lossless for any data, but only helps for x86 and x64 code, so the builder
// uses it on the code section of programs, and names that range in the pax
// record SB.x86="<offset> <size>".
// ---------------------------------------------------------------------------
class X86Decoder {
public:
    void Reset() { pc_ = 0; state_ = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL; buf_.clear(); }
    // Calls out(data, size) with decoded data. A few bytes are held back until
    // the next call, so `last` must be set with the end of the range.
    template <class F>
    bool Feed(const BYTE* p, size_t n, bool last, F&& out) {
        buf_.insert(buf_.end(), p, p + n);
        size_t done = buf_.empty() ? 0 : (size_t)(z7_BranchConvSt_X86_Dec(buf_.data(), buf_.size(), pc_, &state_) - buf_.data());
        if (last) done = buf_.size();
        pc_ += (UInt32)done;
        bool ok = !done || out(buf_.data(), done);
        buf_.erase(buf_.begin(), buf_.begin() + done);
        return ok;
    }

private:
    UInt32 pc_ = 0, state_ = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
    std::vector<BYTE> buf_;
};

// ---------------------------------------------------------------------------
// UNINST resource: uninstall.exe, packed with LZMA2 against a "context" of data
// the installer contains anyway: its own program code, icons and web UI, which
// are mostly the same as the uninstaller's. Both sides build the context and
// put it in the dictionary first; only the uninstaller's own data is stored.
// The resource is UninstHeader + LZMA2 chunks, or uninstall.exe as it is.
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct UninstHeader {
    char magic[4];         // "SPUN"
    uint32_t flags;        // kUninst*
    uint32_t rawSize;      // size of uninstall.exe
    uint32_t contextSize;
    uint32_t contextUsed;  // the stream starts here, in the zeros that end the context
    uint32_t dictProp;     // LZMA2 dictionary-size property
    uint8_t sha256[32];    // of uninstall.exe
};
#pragma pack(pop)
constexpr char kUninstMagic[4] = {'S', 'P', 'U', 'N'};
constexpr uint32_t kUninstUiPacked = 1;  // the context has the WEBUI resource as stored
constexpr uint32_t kUninstUiRaw = 2;     // ... or its unpacked files
constexpr size_t kUninstContextPad = 4096;
constexpr size_t kUninstMaxUi = 32u << 20;    // larger web UIs are not used as context
constexpr size_t kUninstMaxSize = 96u << 20;  // context + uninstall.exe
constexpr size_t kStubHead = 4u << 20;        // the stub's code is in the first part of the file

// Appends the .text and .rdata sections of a program, given the start of its
// file, to the context. The builder fills in the payload binding (see
// kBindMarker) after packing, so its hash counts as zeros.
inline bool AddProgramContext(const BYTE* pe, size_t n, std::vector<BYTE>& ctx) {
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS64 nt;
    if (n < sizeof(dos)) return false;
    memcpy(&dos, pe, sizeof(dos));
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0 || (size_t)dos.e_lfanew + sizeof(nt) > n) return false;
    memcpy(&nt, pe + dos.e_lfanew, sizeof(nt));
    if (nt.Signature != IMAGE_NT_SIGNATURE) return false;
    size_t at = (size_t)dos.e_lfanew + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    int found = 0;
    for (unsigned i = 0; i < nt.FileHeader.NumberOfSections; ++i, at += sizeof(IMAGE_SECTION_HEADER)) {
        IMAGE_SECTION_HEADER s;
        if (at + sizeof(s) > n) return false;
        memcpy(&s, pe + at, sizeof(s));
        if (memcmp(s.Name, ".text\0\0", 8) != 0 && memcmp(s.Name, ".rdata\0", 8) != 0) continue;
        if ((ULONGLONG)s.PointerToRawData + s.SizeOfRawData > n) return false;
        size_t start = ctx.size();
        ctx.insert(ctx.end(), pe + s.PointerToRawData, pe + s.PointerToRawData + s.SizeOfRawData);
        for (size_t k = start; k + 48 <= ctx.size(); ++k)
            if (ctx[k] == (BYTE)kBindMarker[0] && !memcmp(&ctx[k], kBindMarker, 16)) memset(&ctx[k + 16], 0, 32);
        ++found;
    }
    return found == 2;
}

inline void* ToolAlloc(ISzAllocPtr, size_t n) { return malloc(n); }
inline void ToolFree(ISzAllocPtr, void* p) { free(p); }

// Unpacks uninstall.exe. The context goes in as stored LZMA2 chunks, so the
// decoder has it in its dictionary when the real chunks start.
inline bool UnpackUninstaller(const BYTE* res, size_t n, const std::vector<BYTE>& ctx, std::vector<BYTE>& out) {
    static const ISzAlloc alloc = {ToolAlloc, ToolFree};
    out.clear();
    UninstHeader h;
    if (n < sizeof(h)) return false;
    memcpy(&h, res, sizeof(h));
    if (memcmp(h.magic, kUninstMagic, 4) != 0 || h.contextSize != ctx.size() || h.contextUsed > h.contextSize || !h.contextUsed ||
        (ULONGLONG)h.contextSize + h.rawSize > kUninstMaxSize || h.dictProp > 40)
        return false;
    CLzma2Dec d;
    Lzma2Dec_CONSTRUCT(&d);
    if (Lzma2Dec_Allocate(&d, (Byte)h.dictProp, &alloc) != SZ_OK) return false;
    Lzma2Dec_Init(&d);
    std::vector<BYTE> buf(1u << 16);
    out.reserve(h.rawSize);
    size_t pos = 0;  // in context + uninstall.exe
    bool finished = false;
    auto feed = [&](const BYTE* p, size_t size) {
        for (;;) {
            SizeT outLen = buf.size(), inLen = size;
            ELzmaStatus status;
            if (Lzma2Dec_DecodeToBuf(&d, buf.data(), &outLen, p, &inLen, LZMA_FINISH_ANY, &status) != SZ_OK) return false;
            p += inLen;
            size -= inLen;
            size_t skip = pos < h.contextSize ? std::min<size_t>(outLen, h.contextSize - pos) : 0;
            if (out.size() + (outLen - skip) > h.rawSize) return false;
            out.insert(out.end(), buf.data() + skip, buf.data() + outLen);
            pos += outLen;
            finished = status == LZMA_STATUS_FINISHED_WITH_MARK;
            if (finished || (!inLen && !outLen)) return size == 0;  // the end, or more input needed
        }
    };
    bool ok = true;
    for (size_t done = 0; ok && done < h.contextUsed;) {
        size_t take = std::min<size_t>(h.contextUsed - done, 1u << 16);
        const BYTE head[3] = {(BYTE)(done ? 2 : 1), (BYTE)((take - 1) >> 8), (BYTE)(take - 1)};
        ok = feed(head, 3) && feed(ctx.data() + done, take);
        done += take;
    }
    ok = ok && feed(res + sizeof(h), n - sizeof(h)) && finished && out.size() == h.rawSize;
    Lzma2Dec_Free(&d, &alloc);
    uint8_t digest[32];
    ok = ok && Sha256(out.data(), out.size(), digest) && !memcmp(digest, h.sha256, 32);
    if (!ok) out.clear();
    return ok;
}

}  // namespace sp
