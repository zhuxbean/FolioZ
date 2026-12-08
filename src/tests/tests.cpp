// 原生测试（一期第一块）：DatCodec 往返 / 编码嗅探 / BookInfo / 页序列与目录映射。
// 用法: uvztests.exe <样本目录> <test-wp0.uvz 路径>   （Windows 路径，ASCII 即可）
// 退出码 0 = 全部通过；输出末行 TOTAL pass=<n> fail=<m>。
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <cstring>
#include <string>
#include <vector>

#include "booksource.h"
#include "cpconv.h"
#include "datcodec.h"
#include "fileassoc.h"
#include "nettoc.h"
#include "nettoc_fixtures.h"
#include "health.h"
#include "imgpipe.h"
#include "mediasource.h"
#include "miniz.h"
#include "ocr.h"
#include "ocrbatch.h"
#include "ocrort.h"
#include "ocrpdf.h"
#include "ocrpipe.h"
#include "pdfexport.h"
#include "viewlogic.h"
#include "zipcrypto.h"
#include "ziputil.h"

#include <shlwapi.h>
#include <wincodec.h>

namespace {

int g_pass = 0, g_fail = 0;

void Check(bool cond, const char* name) {
    if (cond) { ++g_pass; std::printf("PASS %s\n", name); }
    else { ++g_fail; std::printf("FAIL %s\n", name); }
}

std::wstring ToWide(const char* s) {
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_ACP, 0, s, -1, w.data(), n);
    if (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}

bool ReadFileBytes(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    out.assign(static_cast<size_t>(sz.QuadPart), 0);
    size_t done = 0;
    bool ok = true;
    while (done < out.size()) {
        DWORD got = 0;
        if (!ReadFile(h, out.data() + done, static_cast<DWORD>(out.size() - done), &got, nullptr) || got == 0) { ok = false; break; }
        done += got;
    }
    CloseHandle(h);
    return ok;
}

bool WriteFileBytes(const std::wstring& path, const uint8_t* data, size_t len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr) != 0;
    CloseHandle(h);
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    // --cvbin <in.pgm> <out.pgm> <method 1|2> <block> <c>：OpenCV 口径
    // 二值化跨实现比对工具（测试侧；与 cv2.adaptiveThreshold 逐像素对照）。
    if (argc >= 2 && std::strcmp(argv[1], "--cvbin") == 0) {
        if (argc < 7) {
            std::printf("usage: uvztests.exe --cvbin <in.pgm> <out.pgm> <method> <block> <c>\n");
            return 9;
        }
        std::vector<uint8_t> pgm;
        {
            FILE* f = nullptr;
            fopen_s(&f, argv[2], "rb");
            if (!f) { std::printf("cvbin: cannot open input\n"); return 9; }
            uint8_t chunk[65536];
            size_t n;
            while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0)
                pgm.insert(pgm.end(), chunk, chunk + n);
            std::fclose(f);
        }
        // P5 头解析（支持 # 注释行）
        size_t pos = 0;
        auto nextTok = [&]() -> std::string {
            while (pos < pgm.size()) {
                uint8_t ch = pgm[pos];
                if (ch == '#') { while (pos < pgm.size() && pgm[pos] != '\n') ++pos; }
                else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') ++pos;
                else break;
            }
            size_t start = pos;
            while (pos < pgm.size() && pgm[pos] != ' ' && pgm[pos] != '\t' && pgm[pos] != '\r' &&
                   pgm[pos] != '\n')
                ++pos;
            return std::string(reinterpret_cast<const char*>(pgm.data() + start), pos - start);
        };
        if (nextTok() != "P5") { std::printf("cvbin: not P5\n"); return 9; }
        int w = std::atoi(nextTok().c_str());
        int h = std::atoi(nextTok().c_str());
        int maxv = std::atoi(nextTok().c_str());
        ++pos; // maxval 后的单个空白字节
        if (w <= 0 || h <= 0 || maxv != 255 ||
            pgm.size() < pos + static_cast<size_t>(w) * h) {
            std::printf("cvbin: bad pgm\n");
            return 9;
        }
        PixImage img;
        img.w = w;
        img.h = h;
        img.px.resize(static_cast<size_t>(w) * h);
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            int g = pgm[pos + i];
            img.px[i] = MakeRGB(g, g, g);
        }
        int method = std::atoi(argv[4]);
        int block = std::atoi(argv[5]);
        int cval = std::atoi(argv[6]);
        if (method == 1) BinarizeCvMean(img, block, cval);
        else BinarizeCvGauss(img, block, cval);
        FILE* f = nullptr;
        fopen_s(&f, argv[3], "wb");
        if (!f) { std::printf("cvbin: cannot open output\n"); return 9; }
        std::fprintf(f, "P5\n%d %d\n255\n", w, h);
        for (uint32_t px : img.px) {
            uint8_t g = static_cast<uint8_t>(GrayOf(px));
            std::fwrite(&g, 1, 1, f);
        }
        std::fclose(f);
        std::printf("cvbin: %dx%d method=%d block=%d c=%d done\n", w, h, method, block, cval);
        return 0;
    }
    if (argc < 3) {
        std::printf("usage: uvztests.exe <samplesDir> <test-wp0.uvz>\n");
        return 9;
    }
    std::wstring samplesDir = ToWide(argv[1]);
    std::wstring uvzPath = ToWide(argv[2]);
    if (!samplesDir.empty() && samplesDir.back() != L'\\') samplesDir += L'\\';

    // ---------- DatCodec：真实样本解析 ----------
    std::vector<uint8_t> sampleDat;
    Check(ReadFileBytes(samplesDir + L"bookcontents_sample.dat", sampleDat), "read sample dat");
    BookContentsResult parsed = ParseBookContents(sampleDat.data(), sampleDat.size());
    Check(parsed.ok, "sample parse ok");
    Check(parsed.entries.size() == 267, "sample entries == 267");
    if (parsed.entries.size() == 267) {
        const auto& e0 = parsed.entries[0];
        Check(e0.title == L"第一章  医疗损害赔偿诉讼概述" && e0.depth == 1 && e0.page == 1 && e0.field5 == 5,
              "entry[0] title/depth/page/field5");
        Check(parsed.entries[1].depth == 2 && parsed.entries[1].page == 3, "entry[1] depth2 page3");
        Check(parsed.entries[2].depth == 3 && parsed.entries[2].page == 3, "entry[2] depth3 page3");
        Check(parsed.entries[3].depth == 3 && parsed.entries[3].page == 4, "entry[3] depth3 page4");
        const auto& last = parsed.entries[266];
        Check(last.title == L"后记" && last.depth == 1 && last.page == 463, "entry[266] 后记 page463");
        int hist[8] = {0};
        for (const auto& e : parsed.entries)
            if (e.depth >= 0 && e.depth < 8) hist[e.depth]++;
        Check(hist[1] == 9 && hist[2] == 22 && hist[3] == 66 && hist[4] == 170, "depth histogram 9/22/66/170");
    }

    // ---------- DatCodec：写出再读回一致 ----------
    std::vector<uint8_t> written = WriteBookContents(parsed.entries);
    Check(written.size() > 40, "write produces bytes");
    Check(written.size() >= 6 && std::memcmp(written.data(), "SSCNTS", 6) == 0, "written header starts SSCNTS");
    BookContentsResult reparsed = ParseBookContents(written.data(), written.size());
    Check(reparsed.ok && reparsed.entries == parsed.entries, "round-trip entries identical");

    // ---------- DatCodec：UTF-8 嗅探（助手现行写出口径） ----------
    {
        std::wstring text;
        for (const auto& e : parsed.entries) {
            text += e.title + L'|';
            text.append(static_cast<size_t>(e.depth) * 2, L'0');
            text += L'|' + std::to_wstring(e.page) + L"|0|6|\r\n";
        }
        std::string u8 = EncodeUtf8(text);
        std::vector<uint8_t> comp(mz_compressBound(static_cast<mz_ulong>(u8.size())));
        mz_ulong compLen = static_cast<mz_ulong>(comp.size());
        bool cok = mz_compress(comp.data(), &compLen,
                               reinterpret_cast<const uint8_t*>(u8.data()),
                               static_cast<mz_ulong>(u8.size())) == MZ_OK;
        std::vector<uint8_t> dat2(40, 0);
        dat2.insert(dat2.end(), comp.begin(), comp.begin() + compLen);
        BookContentsResult p2 = ParseBookContents(dat2.data(), dat2.size());
        Check(cok && p2.ok && p2.entries == parsed.entries, "utf8-written dat parses identically (sniff)");
    }

    // ---------- DatCodec：坏数据降级 ----------
    {
        std::vector<uint8_t> junk(100, 0xAB);
        Check(!ParseBookContents(junk.data(), junk.size()).ok, "garbage dat -> not ok");
        Check(!ParseBookContents(junk.data(), 30).ok, "short dat -> not ok");
        Check(!ParseBookContents(nullptr, 0).ok, "empty dat -> not ok");
    }

    // ---------- BookInfo：样本（本地留存，未随仓库附带） ----------
    std::vector<uint8_t> sampleInfo;
    Check(ReadFileBytes(samplesDir + L"bookinfo_sample.dat", sampleInfo), "read sample bookinfo");
    BookInfoData info = ParseBookInfo(sampleInfo.data(), sampleInfo.size());
    Check(info.kv.size() == 16, "bookinfo kv == 16");
    Check(!info.Get(L"书名").empty(), "bookinfo 书名 non-empty");
    Check(!info.Get(L"SS号").empty(), "bookinfo SS号 non-empty");
    Check(!info.Get(L"页数").empty(), "bookinfo 页数 non-empty");
    Check(info.Has(L"DX号") && info.Has(L"分类ID"), "bookinfo DX号/分类ID retained");

    // ---------- BookSource：test-wp0.uvz 页序列与目录映射 ----------
    std::wstring err;
    auto book = OpenBook(uvzPath, err);
    Check(book != nullptr, "open test-wp0.uvz");
    if (book) {
        Check(book->title == L"WP0测试书", "uvz title from BookInfo");
        Check(book->pages.size() == 10, "uvz pages == 10");
        const wchar_t* wantNames[10] = {L"cov001.pdg", L"fow001.pdg", L"!00001.pdg",
                                        L"000001.pdg", L"000002.pdg", L"000003.pdg",
                                        L"000004.pdg", L"000005.pdg", L"000006.pdg", L"bac001.pdg"};
        bool namesOk = book->pages.size() == 10;
        for (size_t i = 0; namesOk && i < 10; ++i) namesOk = book->pages[i].name == wantNames[i];
        Check(namesOk, "uvz page order cov/fow/!00001/body x6/bac");
        const SegKind wantSeg[10] = {SegKind::Cov, SegKind::Fow, SegKind::Toc,
                                     SegKind::Body, SegKind::Body, SegKind::Body,
                                     SegKind::Body, SegKind::Body, SegKind::Body, SegKind::Bac};
        bool segOk = book->pages.size() == 10;
        for (size_t i = 0; segOk && i < 10; ++i) segOk = book->pages[i].seg == wantSeg[i];
        Check(segOk, "uvz segment assignment");
        Check(book->hasContentsDat, "uvz has BookContents.dat");
        Check(book->toc.size() == 5, "uvz toc == 5");
        if (book->toc.size() == 5) {
            const wchar_t* wantTitle[5] = {L"第一章", L"第一节", L"第二节", L"第二章", L"附录"};
            const int wantDepth[5] = {1, 2, 2, 1, 2};
            const int wantPage[5] = {1, 2, 4, 5, 6};
            const int wantTarget[5] = {3, 4, 6, 7, 8};
            bool tocOk = true, tgtOk = true;
            for (size_t i = 0; i < 5; ++i) {
                tocOk = tocOk && book->toc[i].title == wantTitle[i] &&
                        book->toc[i].depth == wantDepth[i] && book->toc[i].page == wantPage[i];
                tgtOk = tgtOk && book->tocTarget[i] == wantTarget[i];
            }
            Check(tocOk, "uvz toc titles/depths/pages");
            Check(tgtOk, "uvz toc page->body seq mapping (spec sec.6)");
        }
        std::vector<uint8_t> page0;
        Check(book->ReadPage(3, page0) && page0.size() > 2 && page0[0] == 0xFF && page0[1] == 0xD8,
              "uvz body page 1 is bare JPEG (SOI)");
    } else {
        std::printf("  open error: %s\n", EncodeUtf8(err).c_str());
    }

    // ---------- BookSource：PDG 散页文件夹 + 无 dat 平铺回退 ----------
    {
        wchar_t tmpDir[MAX_PATH];
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring dir = std::wstring(tmpDir) + L"uvztest_folder\\";
        CreateDirectoryW(dir.c_str(), nullptr);
        const uint8_t dummy[4] = {0xFF, 0xD8, 0xFF, 0xD9};
        WriteFileBytes(dir + L"cov001.pdg", dummy, 4);
        WriteFileBytes(dir + L"000001.pdg", dummy, 4);
        WriteFileBytes(dir + L"000002.pdg", dummy, 4);
        WriteFileBytes(dir + L"zzz.txt", dummy, 4); // 规则外文件应被忽略
        std::wstring ferr;
        auto fb = OpenBook(dir, ferr);
        Check(fb != nullptr, "open folder book");
        if (fb) {
            Check(fb->pages.size() == 3, "folder pages == 3 (stray file ignored)");
            Check(!fb->hasContentsDat && fb->toc.size() == 3, "folder flat toc fallback == 3");
            Check(fb->tocTarget.size() == 3 && fb->tocTarget[2] == 2, "folder flat toc targets self");
            Check(fb->title == L"uvztest_folder", "folder title fallback = dir name");
        }
        // 再放入 _bookcontents.dat（文件夹侧命名），目录应来自 dat
        std::vector<TocEntry> fe = {{L"第一章", 1, 1, 5}, {L"第一节", 2, 2, 5}};
        std::vector<uint8_t> datBytes = WriteBookContents(fe);
        WriteFileBytes(dir + L"_bookcontents.dat", datBytes.data(), datBytes.size());
        auto fb2 = OpenBook(dir, ferr);
        Check(fb2 != nullptr && fb2->hasContentsDat && fb2->toc.size() == 2 &&
                  fb2->toc[0].title == L"第一章" && fb2->tocTarget[1] == 2,
              "folder _bookcontents.dat picked up");
        DeleteFileW((dir + L"cov001.pdg").c_str());
        DeleteFileW((dir + L"000001.pdg").c_str());
        DeleteFileW((dir + L"000002.pdg").c_str());
        DeleteFileW((dir + L"zzz.txt").c_str());
        DeleteFileW((dir + L"_bookcontents.dat").c_str());
        RemoveDirectoryW(dir.c_str());
    }

    // ================= 一期第二块：Health 体检 / 修复 / PdfExport =================
    {
        wchar_t tmpDir[MAX_PATH];
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring tdir = std::wstring(tmpDir) + L"uvztest2\\";
        CreateDirectoryW(tdir.c_str(), nullptr);
        const std::vector<uint8_t> dummy = {0xFF, 0xD8, 0xFF, 0xD9};
        auto makeInfo = [](const wchar_t* title) {
            BookInfoData d;
            d.kv.push_back({L"书名", title});
            d.kv.push_back({L"作者", L"测试作者"});
            return WriteBookInfo(d);
        };
        auto makeContents = []() {
            return WriteBookContents(std::vector<TocEntry>{{L"第一章", 1, 1, 5}});
        };
        auto makePkg = [&](const std::wstring& name,
                           std::vector<std::pair<std::wstring, std::vector<uint8_t>>> ms) {
            std::vector<MemberItem> items;
            for (auto& m : ms) {
                MemberItem it;
                it.name = it.originalName = m.first;
                it.bytes = std::move(m.second);
                items.push_back(std::move(it));
            }
            PackageTransform t;
            std::wstring err;
            std::wstring path = tdir + name;
            bool ok = WritePackageFile(items, t, path, err);
            if (!ok) std::printf("  makePkg %s failed: %s\n", EncodeUtf8(name).c_str(),
                                 EncodeUtf8(err).c_str());
            return path;
        };
        auto hasIssue = [](const HealthReport& r, IssueKind k) {
            for (const auto& i : r.issues)
                if (i.kind == k) return true;
            return false;
        };
        auto issueDetail = [](const HealthReport& r, IssueKind k) {
            for (const auto& i : r.issues)
                if (i.kind == k) return i.detail;
            return std::wstring();
        };

        // ---- DiagnoseBookContents 三态 ----
        {
            BookContentsResult r;
            std::vector<uint8_t> tiny(10, 0);
            Check(DiagnoseBookContents(tiny.data(), tiny.size(), r) == ContentsDiag::TooShort,
                  "diag: short dat -> TooShort");
            std::vector<uint8_t> junk(120, 0xAB);
            Check(DiagnoseBookContents(junk.data(), junk.size(), r) == ContentsDiag::ZlibFail,
                  "diag: garbage dat -> ZlibFail");
            std::vector<uint8_t> emptyDat = WriteBookContents({});
            Check(DiagnoseBookContents(emptyDat.data(), emptyDat.size(), r) == ContentsDiag::Empty,
                  "diag: zero-entry dat -> Empty");
        }

        // ---- 夹具 A：缺 BookContents.dat ----
        std::wstring pathA = makePkg(L"nodat.uvz",
                                     {{L"BookInfo.dat", makeInfo(L"测试书")},
                                      {L"cov001.jpg", dummy},
                                      {L"000001.jpg", dummy},
                                      {L"000002.jpg", dummy}});
        {
            HealthReport rep = RunHealthCheck(pathA);
            Check(rep.sourceOk && rep.isZip, "health A: source ok (zip)");
            Check(rep.pageCount == 3, "health A: pageCount == 3");
            Check(hasIssue(rep, IssueKind::ContentsMissing), "health A: ContentsMissing reported");
            Check(!hasIssue(rep, IssueKind::InfoMissing) && !hasIssue(rep, IssueKind::InfoTitleEmpty),
                  "health A: info fine");
            bool fixable = false;
            for (const auto& i : rep.issues)
                if (i.kind == IssueKind::ContentsMissing) fixable = i.fixable;
            Check(fixable, "health A: ContentsMissing fixable");
        }

        // ---- 夹具 B：dat 字节损坏 ----
        {
            std::vector<uint8_t> corrupt = makeContents();
            for (size_t i = 50; i < corrupt.size() && i < 58; ++i) corrupt[i] ^= 0xFF;
            std::wstring pathB = makePkg(L"baddat.uvz",
                                         {{L"BookInfo.dat", makeInfo(L"测试书")},
                                          {L"BookContents.dat", corrupt},
                                          {L"000001.jpg", dummy}});
            HealthReport rep = RunHealthCheck(pathB);
            Check(hasIssue(rep, IssueKind::ContentsInvalid), "health B: corrupted dat -> ContentsInvalid");
        }

        // ---- 夹具 C：缺 BookInfo.dat ----
        {
            std::wstring pathC = makePkg(L"noinfo.uvz",
                                         {{L"BookContents.dat", makeContents()},
                                          {L"000001.jpg", dummy}});
            HealthReport rep = RunHealthCheck(pathC);
            Check(hasIssue(rep, IssueKind::InfoMissing), "health C: InfoMissing reported");
            Check(!hasIssue(rep, IssueKind::ContentsMissing), "health C: contents fine");
        }

        // ---- 夹具 D：命名不合规 + 重命名推断 ----
        std::wstring pathD = makePkg(L"badnames.uvz",
                                     {{L"BookInfo.dat", makeInfo(L"测试书")},
                                      {L"BookContents.dat", makeContents()},
                                      {L"cov001.jpg", dummy},
                                      {L"cov.jpg", dummy},
                                      {L"000001.jpg", dummy},
                                      {L"page3.jpg", dummy},
                                      {L"scan2.png", dummy}});
        {
            HealthReport rep = RunHealthCheck(pathD);
            int badCount = 0;
            for (const auto& i : rep.issues)
                if (i.kind == IssueKind::BadPageName) ++badCount;
            Check(badCount == 3, "health D: 3 bad names");
            Check(rep.renames.size() == 3, "health D: 3 rename proposals");
            auto findRename = [&](const wchar_t* from) -> std::wstring {
                for (const auto& rp : rep.renames)
                    if (rp.from == from) return rp.to;
                return L"";
            };
            Check(findRename(L"page3.jpg") == L"000003.jpg", "health D: page3.jpg -> 000003.jpg");
            Check(findRename(L"cov.jpg") == L"cov002.jpg", "health D: cov.jpg -> cov002.jpg (append)");
            Check(findRename(L"scan2.png") == L"000002.png", "health D: scan2.png -> 000002.png");
        }

        // ---- 夹具 E：缺页 + 重号（只报告） ----
        {
            std::wstring pathE = makePkg(L"gap.uvz",
                                         {{L"BookInfo.dat", makeInfo(L"测试书")},
                                          {L"BookContents.dat", makeContents()},
                                          {L"000001.jpg", dummy},
                                          {L"000002.jpg", dummy},
                                          {L"000002.png", dummy},
                                          {L"000004.jpg", dummy}});
            HealthReport rep = RunHealthCheck(pathE);
            Check(hasIssue(rep, IssueKind::MissingPages), "health E: MissingPages reported");
            Check(issueDetail(rep, IssueKind::MissingPages).find(L"000003") != std::wstring::npos,
                  "health E: missing page is exactly 000003");
            Check(hasIssue(rep, IssueKind::DuplicatePages), "health E: DuplicatePages reported");
            bool anyFixable = false;
            for (const auto& i : rep.issues)
                if ((i.kind == IssueKind::MissingPages || i.kind == IssueKind::DuplicatePages) &&
                    i.fixable)
                    anyFixable = true;
            Check(!anyFixable, "health E: missing/dup are report-only");
        }

        // ---- 修复闭环：缺双 dat 的包 ----
        {
            std::wstring pathR = makePkg(L"broken.uvz",
                                         {{L"cov001.jpg", dummy},
                                          {L"000001.jpg", dummy},
                                          {L"000002.jpg", dummy}});
            std::vector<uint8_t> origBytes;
            Check(ReadFileBytes(pathR, origBytes), "repair: read original pkg bytes");
            HealthReport rep = RunHealthCheck(pathR);
            Check(hasIssue(rep, IssueKind::ContentsMissing) && hasIssue(rep, IssueKind::InfoMissing),
                  "repair: both dats missing reported");
            RepairOptions opt;
            std::wstring outPath, err;
            Check(RepairSource(pathR, rep, opt, outPath, err), "repair: RepairSource ok");
            Check(outPath == pathR, "repair: result path == original path");
            std::vector<uint8_t> bakBytes;
            Check(ReadFileBytes(pathR + L".bak", bakBytes) && bakBytes == origBytes,
                  "repair: .bak exists and is byte-identical to original");
            std::wstring oerr;
            auto book = OpenBook(pathR, oerr);
            Check(book != nullptr, "repair: repaired pkg reopens");
            if (book) {
                Check(book->pages.size() == 3, "repair: pages == 3 after repair");
                Check(book->hasContentsDat, "repair: BookContents.dat restored");
                Check(book->toc.size() == 3, "repair: flat toc == 3 entries");
                Check(book->title == L"broken", "repair: title inferred from file name");
            }
            HealthReport rep2 = RunHealthCheck(pathR);
            Check(!hasIssue(rep2, IssueKind::ContentsMissing) &&
                      !hasIssue(rep2, IssueKind::InfoMissing),
                  "repair: re-check clean for dats");
        }

        // ---- 修复闭环：重命名 ----
        {
            HealthReport rep = RunHealthCheck(pathD);
            RepairOptions opt;
            std::wstring outPath, err;
            Check(RepairSource(pathD, rep, opt, outPath, err), "repair-names: ok");
            bool isZip = false;
            std::wstring merr;
            auto src = OpenMemberSource(pathD, isZip, merr);
            std::vector<MemberItem> members;
            Check(src && ReadAllMembers(*src, members), "repair-names: enumerate repaired pkg");
            auto hasMember = [&](const wchar_t* base) {
                for (const auto& m : members)
                    if (MemberBaseName(m.name) == base) return true;
                return false;
            };
            Check(hasMember(L"000003.jpg") && hasMember(L"cov002.jpg") && hasMember(L"000002.png"),
                  "repair-names: targets present");
            Check(!hasMember(L"page3.jpg") && !hasMember(L"cov.jpg") && !hasMember(L"scan2.png"),
                  "repair-names: old names gone");
            HealthReport rep2 = RunHealthCheck(pathD);
            Check(!hasIssue(rep2, IssueKind::BadPageName), "repair-names: re-check clean");
        }

        // ---- 文件夹来源体检 + 修复成包 ----
        {
            std::wstring fdir = tdir + L"folderbook";
            CreateDirectoryW(fdir.c_str(), nullptr);
            WriteFileBytes(fdir + L"\\000001.jpg", dummy.data(), dummy.size());
            WriteFileBytes(fdir + L"\\000002.jpg", dummy.data(), dummy.size());
            HealthReport rep = RunHealthCheck(fdir);
            Check(rep.sourceOk && !rep.isZip, "health F: folder source ok");
            Check(hasIssue(rep, IssueKind::ContentsMissing) && hasIssue(rep, IssueKind::InfoMissing),
                  "health F: folder missing dats reported");
            RepairOptions opt;
            std::wstring outPath, err;
            Check(RepairSource(fdir, rep, opt, outPath, err), "health F: folder repair ok");
            Check(outPath == fdir + L".uvz", "health F: repair produces sibling .uvz");
            std::wstring oerr;
            auto book = OpenBook(outPath, oerr);
            Check(book && book->pages.size() == 2 && book->hasContentsDat,
                  "health F: produced package opens with contents");
        }

        // ---- PdfExport：结构校验（真实 test-wp0，全 JPEG 页） ----
        {
            std::wstring err;
            auto book = OpenBook(uvzPath, err);
            Check(book != nullptr, "pdf: open wp0");
            if (book) {
                PdfImageInfo pinfo;
                std::vector<uint8_t> page0;
                Check(book->ReadPage(0, page0) && ProbeImageInfo(page0, pinfo) && pinfo.isJpeg &&
                          pinfo.width > 0 && pinfo.height > 0,
                      "pdf: ProbeImageInfo on real JPEG page");
                std::wstring pdfPath = tdir + L"wp0_full.pdf";
                PdfExportOptions opt;
                opt.from = 0;
                opt.to = book->pages.size() - 1;
                std::wstring perr;
                Check(ExportPdf(*book, pdfPath, opt, perr), "pdf: full export ok");
                std::vector<uint8_t> pdf;
                Check(ReadFileBytes(pdfPath, pdf), "pdf: read output");
                auto asText = [&]() {
                    return std::string(reinterpret_cast<const char*>(pdf.data()), pdf.size());
                };
                std::string text = asText();
                Check(text.compare(0, 8, "%PDF-1.4") == 0, "pdf: header %PDF-1.4");
                auto countOccur = [&](const std::string& needle) {
                    size_t n = 0, pos = 0;
                    while ((pos = text.find(needle, pos)) != std::string::npos) {
                        ++n;
                        pos += needle.size();
                    }
                    return n;
                };
                Check(countOccur("/Type /Page /Parent") == 10, "pdf: 10 page objects");
                Check(text.find("/Count 10") != std::string::npos, "pdf: Pages /Count 10");
                Check(text.find("/Outlines") != std::string::npos, "pdf: outlines present");
                // 整本大纲：5 条 dat + 3 条前置段（WP0 只有封面/前言/目录
                // 三段，无书名/版权页），前置在前、顺序固定。
                Check(countOccur(" 0 R /XYZ") == 8, "pdf: 8 outline dests (5 dat + 3 front)");
                {
                    static const char* kFrontHex[3] = {
                        "<FEFF5C019762>", // 封面
                        "<FEFF524D8A00>", // 前言
                        "<FEFF76EE5F55>", // 目录
                    };
                    size_t prev = 0;
                    bool inOrder = true;
                    for (int k = 0; k < 3; ++k) {
                        size_t p = text.find(kFrontHex[k], prev);
                        if (p == std::string::npos) { inOrder = false; break; }
                        prev = p + 1;
                    }
                    Check(inOrder, "pdf: front outline titles in order");
                }
                Check(text.find("<FEFF0057005000306D4B8BD54E66>") != std::string::npos,
                      "pdf: title metadata UTF-16BE hex (WP0测试书)");
                // 无重编码：源页 JPEG 字节必须原样出现在 PDF 流里，且页序正确
                auto findBytes = [&](const std::vector<uint8_t>& needle) -> size_t {
                    if (needle.empty() || pdf.size() < needle.size()) return std::string::npos;
                    for (size_t i = 0; i + needle.size() <= pdf.size(); ++i)
                        if (std::memcmp(pdf.data() + i, needle.data(), needle.size()) == 0)
                            return i;
                    return std::string::npos;
                };
                std::vector<uint8_t> page3;
                book->ReadPage(3, page3);
                size_t pos0 = findBytes(page0);
                size_t pos3 = findBytes(page3);
                Check(pos0 != std::string::npos, "pdf: page0 JPEG stream byte-identical (no re-encode)");
                Check(pos3 != std::string::npos && pos3 > pos0, "pdf: page order preserved");
                // 区间导出：序列 3..4 -> 2 页，书签只剩目标在区间内的 2 条
                std::wstring pdf2Path = tdir + L"wp0_range.pdf";
                PdfExportOptions opt2;
                opt2.from = 3;
                opt2.to = 4;
                Check(ExportPdf(*book, pdf2Path, opt2, perr), "pdf: range export ok");
                std::vector<uint8_t> pdf2;
                ReadFileBytes(pdf2Path, pdf2);
                std::string text2(reinterpret_cast<const char*>(pdf2.data()), pdf2.size());
                size_t nPages2 = 0, pp = 0;
                while ((pp = text2.find("/Type /Page /Parent", pp)) != std::string::npos) {
                    ++nPages2;
                    pp += 8;
                }
                Check(nPages2 == 2, "pdf: range export has 2 pages");
                size_t nDest2 = 0;
                pp = 0;
                while ((pp = text2.find(" 0 R /XYZ", pp)) != std::string::npos) {
                    ++nDest2;
                    pp += 4;
                }
                Check(nDest2 == 2, "pdf: range export outline filtered to 2");
                // 区间 [3,4] 不含任何前置段第一页（0/1/2），前置条目一条不进大纲。
                Check(text2.find("<FEFF5C019762>") == std::string::npos &&
                          text2.find("<FEFF524D8A00>") == std::string::npos &&
                          text2.find("<FEFF76EE5F55>") == std::string::npos,
                      "pdf: range export has no front outline items");
                // 取消：不留半成品文件
                std::wstring pdf3Path = tdir + L"wp0_cancel.pdf";
                PdfExportOptions opt3;
                opt3.from = 0;
                opt3.to = 9;
                opt3.progress = [](size_t, size_t) { return false; };
                std::wstring cerr;
                Check(!ExportPdf(*book, pdf3Path, opt3, cerr) &&
                          GetFileAttributesW(pdf3Path.c_str()) == INVALID_FILE_ATTRIBUTES,
                      "pdf: cancel leaves no output file");
            }
            // PNG 探针：手工 IHDR
            {
                std::vector<uint8_t> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
                                            0, 0, 0, 13, 'I', 'H', 'D', 'R',
                                            0, 0, 0x03, 0x20, 0, 0, 0x02, 0x58,
                                            8, 2, 0, 0, 0, 0, 0, 0, 0};
                PdfImageInfo pi;
                Check(ProbeImageInfo(png, pi) && !pi.isJpeg && pi.width == 800 && pi.height == 600,
                      "pdf: ProbeImageInfo PNG IHDR 800x600");
            }
        }
    }

    // ---------- 第三块 ViewLogic：双页配对 ----------
    {
        // firstAlone=true：组 = [0] [1,2] [3,4] [5,6] …
        Check(DualGroupCount(0, true) == 0 && DualGroupCount(1, true) == 1 &&
                  DualGroupCount(2, true) == 2 && DualGroupCount(5, true) == 3 &&
                  DualGroupCount(10, true) == 6,
              "dual: group count firstAlone");
        Check(DualGroupOfPage(0, true) == 0 && DualGroupOfPage(1, true) == 1 &&
                  DualGroupOfPage(2, true) == 1 && DualGroupOfPage(3, true) == 2 &&
                  DualGroupOfPage(9, true) == 5,
              "dual: page->group firstAlone");
        Check(DualGroupPages(0, 10, true) == std::vector<int>{0} &&
                  DualGroupPages(1, 10, true) == std::vector<int>({1, 2}) &&
                  DualGroupPages(5, 10, true) == std::vector<int>{9},
              "dual: group pages firstAlone");
        // firstAlone=false：组 = [0,1] [2,3] [4] …
        Check(DualGroupCount(5, false) == 3 && DualGroupCount(10, false) == 5,
              "dual: group count paired");
        Check(DualGroupOfPage(0, false) == 0 && DualGroupOfPage(1, false) == 0 &&
                  DualGroupOfPage(4, false) == 2 && DualGroupOfPage(9, false) == 4,
              "dual: page->group paired");
        Check(DualGroupPages(0, 5, false) == std::vector<int>({0, 1}) &&
                  DualGroupPages(2, 5, false) == std::vector<int>{4} &&
                  DualGroupPages(3, 5, false).empty(),
              "dual: group pages paired");
        // 双页+连续（显示模式 3）：布局按组序逐行堆叠，行序 = 组序。
        // test-wp0 的 10 页（cov=0, fow=1, !00001=2, 正文 3..8, bac=9），
        // 首页单页开：行序应为 [0] [1,2] [3,4] [5,6] [7,8] [9]。
        {
            std::vector<std::vector<int>> rows;
            int gc = DualGroupCount(10, true);
            for (int g = 0; g < gc; ++g) rows.push_back(DualGroupPages(g, 10, true));
            Check(rows == std::vector<std::vector<int>>({{0}, {1, 2}, {3, 4}, {5, 6}, {7, 8}, {9}}),
                  "dualcont: row sequence firstAlone (10 pages)");
            // 行内页序连续且覆盖全部页（滚动布局逐行压入的顺序不变量）
            std::vector<int> flat;
            for (auto& r : rows) flat.insert(flat.end(), r.begin(), r.end());
            Check(flat == std::vector<int>({0, 1, 2, 3, 4, 5, 6, 7, 8, 9}),
                  "dualcont: rows flatten to page order");
            // 每页的组首 = GoToPage/StepPage 在双页连续下的落点
            Check(DualGroupStartPage(DualGroupOfPage(2, true), true) == 1 &&
                      DualGroupStartPage(DualGroupOfPage(8, true), true) == 7,
                  "dualcont: group start pages");
            // 首页单页关：行序 [0,1] [2,3] [4,5] [6,7] [8,9]
            std::vector<std::vector<int>> rows2;
            int gc2 = DualGroupCount(10, false);
            for (int g = 0; g < gc2; ++g) rows2.push_back(DualGroupPages(g, 10, false));
            Check(rows2 == std::vector<std::vector<int>>({{0, 1}, {2, 3}, {4, 5}, {6, 7}, {8, 9}}),
                  "dualcont: row sequence paired (10 pages)");
        }
        // 组号 <-> 组首个页 互逆（两种模式抽查全域）
        bool inv = true;
        for (int fa = 0; fa < 2; ++fa)
            for (int n = 1; n <= 12 && inv; ++n)
                for (int p = 0; p < n; ++p) {
                    int g = DualGroupOfPage(p, fa != 0);
                    auto pages = DualGroupPages(g, n, fa != 0);
                    if (pages.empty() || pages.front() != DualGroupStartPage(g, fa != 0) ||
                        std::find(pages.begin(), pages.end(), p) == pages.end())
                        inv = false;
                }
        Check(inv, "dual: group/start inverse over 1..12 pages");
    }

    // ---------- 第三块 ViewLogic：分段跳转映射 ----------
    {
        // 合成页序列：cov,bok,fow,!00001,正文x3,att,bac（无 leg 段）
        std::vector<PageRef> pages;
        auto add = [&](SegKind s, int num) {
            PageRef r;
            r.seg = s;
            r.number = num;
            pages.push_back(r);
        };
        add(SegKind::Cov, 1); add(SegKind::Bok, 1); add(SegKind::Fow, 1); add(SegKind::Toc, 1);
        add(SegKind::Body, 1); add(SegKind::Body, 2); add(SegKind::Body, 3);
        add(SegKind::Att, 1); add(SegKind::Bac, 1);
        auto first = SegmentFirstPages(pages);
        Check(first[0] == 0 && first[1] == 1 && first[2] == -1 && first[3] == 2 &&
                  first[4] == 3 && first[5] == 4 && first[6] == 7 && first[7] == 8,
              "segment: first pages incl. missing leg=-1");
        Check(SegmentFirstPages({}).front() == -1, "segment: empty book all -1");
        Check(std::wstring(SegmentName(0)) == L"封面" && std::wstring(SegmentName(4)) == L"目录" &&
                  std::wstring(SegmentName(7)) == L"封底",
              "segment: names");
        // 真书 test-wp0：cov@0 fow@1 toc@2 body@3 bac@9
        std::wstring err;
        auto book = OpenBook(uvzPath, err);
        Check(book != nullptr, "segment: open test-wp0");
        if (book) {
            auto f2 = SegmentFirstPages(book->pages);
            Check(f2[0] == 0 && f2[3] == 1 && f2[4] == 2 && f2[5] == 3 && f2[7] == 9 &&
                      f2[1] == -1 && f2[2] == -1 && f2[6] == -1,
                  "segment: test-wp0 first pages");
        }
    }

    // ---------- v1.6.6：目录树前置段条目合成计划（纯函数） ----------
    {
        std::array<int, 8> all;
        all.fill(3); // 八段都有首页
        auto items = PlanFrontTocItems(all, {});
        Check(items.size() == 5 && items[0].label == L"封面" && items[0].seg == 0 &&
                  items[1].label == L"书名" && items[1].seg == 1 &&
                  items[2].label == L"版权" && items[2].seg == 2 &&
                  items[3].label == L"前言" && items[3].seg == 3 &&
                  items[4].label == L"目录" && items[4].seg == 4,
              "fronttoc: all five front segments synthesized in order");
        std::array<int, 8> some;
        some.fill(-1);
        some[0] = 0;
        some[4] = 2; // 只有封面与目录段
        auto it2 = PlanFrontTocItems(some, {});
        Check(it2.size() == 2 && it2[0].seg == 0 && it2[1].seg == 4,
              "fronttoc: missing segments skipped");
        auto it3 = PlanFrontTocItems(all, {L"封面", L"目录"});
        Check(it3.size() == 3 && it3[0].seg == 1 && it3[1].seg == 2 && it3[2].seg == 3,
              "fronttoc: dedup against dat top-level titles");
        std::array<int, 8> none;
        none.fill(-1);
        Check(PlanFrontTocItems(none, {}).empty(), "fronttoc: no segments -> none");
        std::array<int, 8> bodyOnly;
        bodyOnly.fill(-1);
        bodyOnly[5] = 0;
        bodyOnly[6] = 9;
        bodyOnly[7] = 10; // 只有正文/附属/封底段
        Check(PlanFrontTocItems(bodyOnly, {}).empty(),
              "fronttoc: body/att/bac never synthesized");
    }

    // ---------- 第三块 ViewLogic：设置 / MRU / 书签 / 每书页码（INI 往返） ----------
    {
        wchar_t tmpDir[MAX_PATH];
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring ini = std::wstring(tmpDir) + L"uvz_viewlogic_test.ini";
        DeleteFileW(ini.c_str());

        ReaderSettings s;
        s.hasWindowRect = true;
        s.winX = 11; s.winY = 22; s.winW = 1234; s.winH = 765;
        s.maximized = true;
        s.toolbarIconSize = 32;
        s.displayMode = 2;
        s.flipRTL = true;
        s.firstAlone = false;
        s.zoomMode = 4;
        s.customScalePct = 175;
        s.showToolbar = false;
        s.showStatus = false;
        s.showPanel = false;
        s.panelTab = 2;
        s.restoreSession = false;
        s.restoreLastPage = false;
        s.lastBook = L"D:\\books\\测试书.uvz";
        s.lastPage = 42;
        SaveSettings(ini, s);
        ReaderSettings r = LoadSettings(ini);
        Check(r.hasWindowRect && r.winX == 11 && r.winY == 22 && r.winW == 1234 && r.winH == 765 &&
                  r.maximized,
              "settings: window rect round-trip");
        Check(r.toolbarIconSize == 32 && r.displayMode == 2 && r.flipRTL && !r.firstAlone &&
                  r.zoomMode == 4 && r.customScalePct == 175,
              "settings: view fields round-trip");
        // 显示模式 3（双页+连续）往返不回落；越界值回落 0
        {
            ReaderSettings s3;
            s3.displayMode = 3;
            SaveSettings(ini, s3);
            Check(LoadSettings(ini).displayMode == 3, "settings: displayMode 3 (dual+cont) round-trip");
            ReaderSettings s9;
            s9.displayMode = 9;
            SaveSettings(ini, s9);
            Check(LoadSettings(ini).displayMode == 0, "settings: displayMode out-of-range falls back to 0");
        }
        Check(!r.showToolbar && !r.showStatus && !r.showPanel && r.panelTab == 2 &&
                  !r.restoreSession && !r.restoreLastPage && r.lastBook == s.lastBook &&
                  r.lastPage == 42,
              "settings: switches + session round-trip");
        // 非法图标档位回落 24
        SaveSettings(ini, [] {
            ReaderSettings d;
            d.toolbarIconSize = 99;
            return d;
        }());
        Check(LoadSettings(ini).toolbarIconSize == 24, "settings: bad icon size falls back to 24");

        // 每书页码：两本书互不干扰，无记录返回 -1
        SaveBookLastPage(ini, L"D:\\a.uvz", 7);
        SaveBookLastPage(ini, L"D:\\b.uvz", 3);
        Check(LoadBookLastPage(ini, L"D:\\a.uvz") == 7 && LoadBookLastPage(ini, L"D:\\b.uvz") == 3 &&
                  LoadBookLastPage(ini, L"D:\\c.uvz") == -1,
              "settings: per-book last page isolated");

        // 多书会话（v1.1.0）：标签组往返、活动下标钳制、空组、旧键清理
        {
            std::vector<std::wstring> grp = {L"D:\\甲.uvz", L"E:\\books\\乙.uvz", L"D:\\丙 文件夹"};
            SaveSessionBooks(ini, grp, 1);
            SessionBooks sb = LoadSessionBooks(ini);
            Check(sb.paths == grp && sb.active == 1, "session: group round-trip + active");
            SaveSessionBooks(ini, grp, 99);
            Check(LoadSessionBooks(ini).active == 2, "session: active clamped to last");
            SaveSessionBooks(ini, {L"D:\\甲.uvz"}, 0);
            SessionBooks sb2 = LoadSessionBooks(ini);
            Check(sb2.paths.size() == 1 && sb2.active == 0, "session: shrink clears stale keys");
            SaveSessionBooks(ini, {}, 0);
            SessionBooks sb3 = LoadSessionBooks(ini);
            Check(sb3.paths.empty() && sb3.active == 0, "session: empty group");
            // 同段邻居键（RestoreSession 属设置）不得被会话保存误伤
            ReaderSettings rs;
            rs.restoreSession = true;
            SaveSettings(ini, rs);
            SaveSessionBooks(ini, grp, 0);
            Check(LoadSettings(ini).restoreSession, "session: save keeps RestoreSession neighbour key");
        }

        // 路径判重键：相对->绝对、大小写、斜杠方向、尾随分隔符都归一
        {
            std::wstring k1 = NormalizePathKey(L"D:\\Books\\A.uvz");
            Check(k1 == NormalizePathKey(L"d:\\books\\a.uvz"), "pathkey: case-insensitive");
            Check(k1 == NormalizePathKey(L"D:/Books/A.uvz"), "pathkey: slash direction");
            Check(NormalizePathKey(L"D:\\Books\\") == NormalizePathKey(L"D:\\Books"),
                  "pathkey: trailing separator stripped");
            Check(k1 != NormalizePathKey(L"D:\\Books\\B.uvz"), "pathkey: distinct files differ");
            Check(NormalizePathKey(L"C:\\") == L"c:\\", "pathkey: drive root keeps separator");
        }

        // MRU：去重、置顶、上限 10、往返
        MruList mru;
        mru.Add(L"D:\\1.uvz");
        mru.Add(L"D:\\2.uvz");
        mru.Add(L"D:\\1.uvz"); // 重复 -> 置顶，不新增
        Check(mru.items.size() == 2 && mru.items[0] == L"D:\\1.uvz" && mru.items[1] == L"D:\\2.uvz",
              "mru: dedupe + move-to-front");
        for (int i = 3; i <= 13; ++i) mru.Add(L"D:\\" + std::to_wstring(i) + L".uvz");
        Check(mru.items.size() == MruList::kMax && mru.items.front() == L"D:\\13.uvz" &&
                  mru.items.back() == L"D:\\4.uvz",
              "mru: capped at 10, oldest dropped");
        SaveMru(ini, mru);
        MruList mru2 = LoadMru(ini);
        Check(mru2.items == mru.items, "mru: save/load round-trip");
        mru2.Remove(L"D:\\13.uvz");
        SaveMru(ini, mru2);
        Check(LoadMru(ini).items.size() == 9 && LoadMru(ini).items.front() == L"D:\\12.uvz",
              "mru: remove persists (no stale keys)");

        // 书签：增 / 同页改名 / 按书隔离 / 删除 / 往返
        std::vector<BookmarkItem> bms;
        Check(UpsertBookmark(bms, {L"D:\\a.uvz", 5, L"甲"}), "bookmarks: add new returns true");
        Check(UpsertBookmark(bms, {L"D:\\a.uvz", 9, L"乙"}), "bookmarks: add second");
        Check(UpsertBookmark(bms, {L"D:\\b.uvz", 5, L"丙"}), "bookmarks: same page other book adds");
        Check(!UpsertBookmark(bms, {L"D:\\a.uvz", 5, L"甲改"}) && bms.size() == 3 &&
                  bms[0].name == L"甲改",
              "bookmarks: same book+page upserts name");
        auto ia = BookmarkIndicesForBook(bms, L"D:\\a.uvz");
        auto ib = BookmarkIndicesForBook(bms, L"D:\\b.uvz");
        Check(ia.size() == 2 && ib.size() == 1 && ib[0] == 2, "bookmarks: per-book isolation");
        SaveBookmarks(ini, bms);
        auto bms2 = LoadBookmarks(ini);
        Check(bms2.size() == 3 && bms2[0].bookPath == L"D:\\a.uvz" && bms2[0].page == 5 &&
                  bms2[0].name == L"甲改" && bms2[2].bookPath == L"D:\\b.uvz",
              "bookmarks: save/load round-trip");
        Check(RemoveBookmarkAt(bms2, 1) && bms2.size() == 2 && !RemoveBookmarkAt(bms2, 99),
              "bookmarks: remove + out-of-range guard");
        SaveBookmarks(ini, bms2);
        Check(LoadBookmarks(ini).size() == 2, "bookmarks: removal persists (section rewritten)");
        DeleteFileW(ini.c_str());
    }

    // ---------- 工具栏缩放组合框：有效倍数 / 预设落点 / 键入解析 ----------
    {
        auto nearEq = [](double a, double b) { return std::fabs(a - b) < 1e-9; };
        // 预设档表：9 档升序，与下拉列表一致
        Check(kZoomComboPresetCount == 9 && kZoomComboPresets[0] == 25 &&
                  kZoomComboPresets[8] == 400,
              "zoomcombo: preset table bounds");
        bool ascending = true;
        for (int i = 1; i < kZoomComboPresetCount; ++i)
            if (kZoomComboPresets[i] <= kZoomComboPresets[i - 1]) ascending = false;
        Check(ascending, "zoomcombo: presets strictly ascending");
        // 适宽：窗口宽 1000 / 内容宽 800 = 1.25 -> 框内显示 125%（与 RebuildLayout 同一实现）
        double fw = ComputeZoomScale(1, false, 1000, 800, 800, 1200, 1.0);
        Check(nearEq(fw, 1.25) && ZoomDisplayPct(fw) == 125,
              "zoomcombo: fit-width effective scale -> display pct");
        // 适页取宽高比小者：min(1000/800, 800/1200) = 2/3 -> 67%
        double fp = ComputeZoomScale(0, false, 1000, 800, 800, 1200, 1.0);
        Check(nearEq(fp, 800.0 / 1200.0) && ZoomDisplayPct(fp) == 67,
              "zoomcombo: fit-page effective scale -> display pct");
        // 适高 = 800/1200；实际大小恒 1.0；自定义透传 customScale
        Check(nearEq(ComputeZoomScale(2, false, 1000, 800, 800, 1200, 1.0), 800.0 / 1200.0) &&
                  nearEq(ComputeZoomScale(3, false, 1000, 800, 800, 1200, 1.0), 1.0) &&
                  nearEq(ComputeZoomScale(4, false, 1000, 800, 800, 1200, 1.75), 1.75),
              "zoomcombo: fit-height / actual / custom scale");
        // 连续模式下适页/适高退化为适宽（与布局引擎同口径）
        Check(nearEq(ComputeZoomScale(0, true, 1000, 800, 800, 1200, 1.0), 1.25) &&
                  nearEq(ComputeZoomScale(2, true, 1000, 800, 800, 1200, 1.0), 1.25),
              "zoomcombo: continuous degrades fit-page/height to fit-width");
        // 内容为空回 1.0；显示百分比的舍入与非法值
        Check(nearEq(ComputeZoomScale(1, false, 1000, 800, 0, 0, 1.0), 1.0) &&
                  ZoomDisplayPct(1.25) == 125 && ZoomDisplayPct(2.0) == 200 &&
                  ZoomDisplayPct(0.0) == 100 && ZoomDisplayPct(-3.0) == 100,
              "zoomcombo: empty content + display pct rounding");
        // 预设档提交的状态机落点：自定义 scale = pct/100，越界夹到 25/400
        Check(nearEq(ZoomScaleForPct(150), 1.5) && nearEq(ZoomScaleForPct(25), 0.25) &&
                  nearEq(ZoomScaleForPct(400), 4.0) && nearEq(ZoomScaleForPct(10), 0.25) &&
                  nearEq(ZoomScaleForPct(999), 4.0),
              "zoomcombo: preset pct lands on custom scale (clamped)");
        // 键入解析：纯数字 / 带 % / 带空白合法；钳制 25..400
        int pct = -1;
        Check(ParseZoomPctInput(L"125", pct) && pct == 125, "zoomcombo: parse plain number");
        Check(ParseZoomPctInput(L"150%", pct) && pct == 150, "zoomcombo: parse with % sign");
        Check(ParseZoomPctInput(L"  200 %  ", pct) && pct == 200,
              "zoomcombo: parse with spaces");
        Check(ParseZoomPctInput(L"10", pct) && pct == 25, "zoomcombo: parse clamps low to 25");
        Check(ParseZoomPctInput(L"9999", pct) && pct == 400, "zoomcombo: parse clamps high to 400");
        Check(ParseZoomPctInput(L"0", pct) && pct == 25, "zoomcombo: parse zero clamps to 25");
        // 非法串一律拒绝
        Check(!ParseZoomPctInput(L"", pct) && !ParseZoomPctInput(L"abc", pct) &&
                  !ParseZoomPctInput(L"12a", pct) && !ParseZoomPctInput(L"%", pct) &&
                  !ParseZoomPctInput(L"1%2", pct) && !ParseZoomPctInput(L"-50", pct) &&
                  !ParseZoomPctInput(L"12.5", pct) && !ParseZoomPctInput(L"   ", pct),
              "zoomcombo: parse rejects invalid strings");
        // 焦点选区判据（v1.3.0 根治）：程序性焦点（未交互）到达 → 清选区；
        // 用户点入/键入（已交互）→ 保留全选；焦点已离开 → 不动。
        Check(ZoomFocusClearSel(true, false), "zoomfocus: programmatic focus clears selection");
        Check(!ZoomFocusClearSel(true, true), "zoomfocus: user-touched focus keeps selection");
        Check(!ZoomFocusClearSel(false, false) && !ZoomFocusClearSel(false, true),
              "zoomfocus: focus gone -> no action");
        // 缩放框状态机（v1.4.1 兜底形态）：全转移表逐项断言。不变量：
        // Display 态只有用户点击能离开；任何提交/取消/失焦路径都回
        // Display；下拉无选中关闭回 Edit（焦点还在编辑部）。
        using ZS = ZoomBoxState;
        using ZE = ZoomBoxEvent;
        Check(ZoomBoxTransition(ZS::Display, ZE::ClickText) == ZS::Edit,
              "zoombox: Display+ClickText -> Edit");
        Check(ZoomBoxTransition(ZS::Display, ZE::ClickChevron) == ZS::Drop,
              "zoombox: Display+ClickChevron -> Drop");
        Check(ZoomBoxTransition(ZS::Display, ZE::DropdownOpen) == ZS::Drop,
              "zoombox: Display+DropdownOpen -> Drop");
        Check(ZoomBoxTransition(ZS::Display, ZE::FocusLost) == ZS::Display &&
                  ZoomBoxTransition(ZS::Display, ZE::SelCommit) == ZS::Display &&
                  ZoomBoxTransition(ZS::Display, ZE::EditCommit) == ZS::Display &&
                  ZoomBoxTransition(ZS::Display, ZE::EditCancel) == ZS::Display &&
                  ZoomBoxTransition(ZS::Display, ZE::DropdownCloseIdle) == ZS::Display,
              "zoombox: Display absorbs non-click events");
        Check(ZoomBoxTransition(ZS::Edit, ZE::DropdownOpen) == ZS::Drop &&
                  ZoomBoxTransition(ZS::Edit, ZE::ClickChevron) == ZS::Drop,
              "zoombox: Edit+dropdown -> Drop");
        Check(ZoomBoxTransition(ZS::Edit, ZE::SelCommit) == ZS::Display &&
                  ZoomBoxTransition(ZS::Edit, ZE::EditCommit) == ZS::Display &&
                  ZoomBoxTransition(ZS::Edit, ZE::EditCancel) == ZS::Display &&
                  ZoomBoxTransition(ZS::Edit, ZE::FocusLost) == ZS::Display,
              "zoombox: Edit exits -> Display");
        Check(ZoomBoxTransition(ZS::Edit, ZE::ClickText) == ZS::Edit &&
                  ZoomBoxTransition(ZS::Edit, ZE::DropdownCloseIdle) == ZS::Edit,
              "zoombox: Edit stays on click/idle-close");
        Check(ZoomBoxTransition(ZS::Drop, ZE::SelCommit) == ZS::Display &&
                  ZoomBoxTransition(ZS::Drop, ZE::FocusLost) == ZS::Display,
              "zoombox: Drop commit/lost -> Display");
        Check(ZoomBoxTransition(ZS::Drop, ZE::DropdownCloseIdle) == ZS::Edit,
              "zoombox: Drop idle-close -> Edit");
        Check(ZoomBoxTransition(ZS::Drop, ZE::DropdownOpen) == ZS::Drop &&
                  ZoomBoxTransition(ZS::Drop, ZE::ClickText) == ZS::Drop,
              "zoombox: Drop stays on open/click");
    }

    // ---------- 主窗口初始状态（v1.4.1） ----------
    {
        std::vector<WinRectI> one{{0, 0, 1920, 1080}};
        std::vector<WinRectI> two{{0, 0, 1920, 1080}, {1920, 0, 1680, 1050}};
        Check(RectVisibleOnAnyMonitor({100, 100, 1100, 750}, one),
              "winstate: rect fully on monitor is visible");
        Check(RectVisibleOnAnyMonitor({2000, 100, 1100, 750}, two),
              "winstate: rect on second monitor is visible");
        Check(!RectVisibleOnAnyMonitor({5000, 100, 1100, 750}, two),
              "winstate: rect beyond all monitors is invisible");
        Check(!RectVisibleOnAnyMonitor({-2000, 100, 1100, 750}, one),
              "winstate: rect on removed left monitor is invisible");
        Check(RectVisibleOnAnyMonitor({1800, 100, 1100, 750}, one),
              "winstate: rect straddling edge with >=100px visible counts");
        Check(!RectVisibleOnAnyMonitor({1850, 100, 1100, 750}, one),
              "winstate: 70px edge overlap does not count as visible");
        Check(!RectVisibleOnAnyMonitor({1900, 100, 1100, 750}, one),
              "winstate: 20px sliver does not count as visible");
        Check(!RectVisibleOnAnyMonitor({100, 1040, 1100, 750}, one),
              "winstate: 40px-high sliver does not count as visible");
        Check(!RectVisibleOnAnyMonitor({0, 0, 0, 0}, one),
              "winstate: empty rect is invisible");
        Check(DecideInitialShow(false, false, false) == InitialShow::Maximized,
              "winstate: first launch (no saved rect) -> maximized");
        Check(DecideInitialShow(true, true, false) == InitialShow::Maximized,
              "winstate: saved maximized -> maximized");
        Check(DecideInitialShow(true, false, true) == InitialShow::Normal,
              "winstate: saved rect visible -> normal restore");
        Check(DecideInitialShow(true, false, false) == InitialShow::Maximized,
              "winstate: saved rect invisible -> fallback maximized");
    }

    // ---------- 连续滚动锚点补偿（双页连滚跳动修复） ----------
    {
        auto nearEq = [](double a, double b) { return std::fabs(a - b) < 0.01; };
        // 旧布局：三页高 1000，行距 12；滚动到第 2 页内 488 处。
        std::vector<AnchorPlaced> oldL{{0, 0, 1000}, {1, 1012, 1000}, {2, 2024, 1000}};
        // 新布局：第 1 页实测高度变 1200（估计被修正），后续页整体下移 200。
        std::vector<AnchorPlaced> newL{{0, 0, 1200}, {1, 1212, 1000}, {2, 2224, 1000}};
        Check(nearEq(AnchorScrollY(oldL, 1.0, 1500, newL, 1.0), 1700),
              "anchor: height change above anchor shifts scrollY by the same delta");
        // 锚点页本身高度变化（第 2 页变高）不影响其顶边位置 -> scrollY 不变。
        std::vector<AnchorPlaced> newL2{{0, 0, 1000}, {1, 1012, 1400}, {2, 2424, 1000}};
        Check(nearEq(AnchorScrollY(oldL, 1.0, 1500, newL2, 1.0), 1500),
              "anchor: anchor page's own height change keeps scrollY");
        // 纯缩放变化（适宽随窗口变）：位置按新 scale 等比保持。
        Check(nearEq(AnchorScrollY(oldL, 1.0, 1500, oldL, 2.0), 3000),
              "anchor: pure scale change preserves position proportionally");
        // 视口顶落在行间隙（GAP）里：锚点为下一页，偏移为负，同样精确。
        std::vector<AnchorPlaced> newL3{{0, 0, 1100}, {1, 1112, 1000}, {2, 2124, 1000}};
        Check(nearEq(AnchorScrollY(oldL, 1.0, 1006, newL3, 1.0), 1106),
              "anchor: scroll in row gap anchors to next page with negative offset");
        // 不补偿的情形：未滚动 / 空布局 / 锚点页消失 / 滚过末尾。
        Check(AnchorScrollY(oldL, 1.0, 0, newL, 1.0) == -1.0, "anchor: no scroll -> -1");
        Check(AnchorScrollY({}, 1.0, 100, newL, 1.0) == -1.0, "anchor: empty old -> -1");
        std::vector<AnchorPlaced> gone{{0, 0, 1000}, {2, 1012, 1000}};
        Check(AnchorScrollY(oldL, 1.0, 1500, gone, 1.0) == -1.0,
              "anchor: anchor page vanished -> -1");
        Check(AnchorScrollY(oldL, 1.0, 99999, newL, 1.0) == -1.0,
              "anchor: scrolled past end -> -1");
    }

    // ================= 二期：图像处理管线（合成夹具数值验证） =================
    {
        auto mkImg = [](int w, int h, uint32_t fill) {
            PixImage im;
            im.w = w;
            im.h = h;
            im.px.assign(static_cast<size_t>(w) * h, fill);
            return im;
        };
        auto fillRect = [](PixImage& im, int x, int y, int w, int h, uint32_t c) {
            for (int yy = y; yy < y + h && yy < im.h; ++yy)
                for (int xx = x; xx < x + w && xx < im.w; ++xx)
                    if (xx >= 0 && yy >= 0) im.At(xx, yy) = c;
        };
        const uint32_t kWhite = MakeRGB(255, 255, 255);
        const uint32_t kBlack = MakeRGB(0, 0, 0);
        auto grayOf = [](const PixImage& im) {
            std::vector<uint8_t> g;
            ToGray(im, g);
            return g;
        };
        // 行投影峰值（文字行对齐程度）：Σ 每行暗像素数²
        auto projScore = [&](const PixImage& im) {
            auto g = grayOf(im);
            double s = 0;
            for (int y = 0; y < im.h; ++y) {
                long cnt = 0;
                for (int x = 0; x < im.w; ++x)
                    if (g[static_cast<size_t>(y) * im.w + x] < 128) ++cnt;
                s += static_cast<double>(cnt) * cnt;
            }
            return s;
        };

        // ---- 参数序列化 / 预设 ----
        {
            PipeParams d;
            PipeParams back;
            Check(PipeParams::Parse(d.Signature(), back) && back == d, "pipe: default sig round-trip");
            PipeParams ph = PipePresetPhoto(), pr = PipePresetPrint(), tx = PipePresetText();
            PipeParams b2;
            Check(PipeParams::Parse(ph.Signature(), b2) && b2 == ph, "pipe: photo preset round-trip");
            Check(ph.Signature() != pr.Signature() && pr.Signature() != tx.Signature() &&
                      ph.Signature() != tx.Signature(),
                  "pipe: three presets distinct");
            Check(ph.illum && pr.sharpen && tx.binarize, "pipe: preset key switches");
            PipeParams junk;
            Check(!PipeParams::Parse("garbage", junk), "pipe: parse rejects garbage");
            Check(!d.AnyPixelOp() && ph.AnyPixelOp(), "pipe: AnyPixelOp");
        }

        // ---- 纠斜：旋转 2° 的横线页，测角误差 ≤0.1°（2026-12-04 收紧口径），转正后投影峰值恢复 ----
        {
            PixImage im = mkImg(800, 1000, kWhite);
            for (int y : {150, 350, 550, 750}) fillRect(im, 100, y, 600, 6, kBlack);
            double flat = projScore(im);
            RotateImageCW(im, 2.0);
            auto g = grayOf(im);
            double det = DetectSkewDeg(g, im.w, im.h);
            Check(std::fabs(det - 2.0) <= 0.1, "pipe skew: detects +2.0deg within 0.1");
            double tilted = projScore(im);
            RotateImageCW(im, -det);
            double fixed = projScore(im);
            auto g2 = grayOf(im);
            Check(std::fabs(DetectSkewDeg(g2, im.w, im.h)) <= 0.1, "pipe skew: residual <= 0.1deg");
            Check(fixed > tilted * 1.3 && fixed > flat * 0.7, "pipe skew: projection peak restored");
        }

        // ---- 纠斜小角度：0.7° 倾角同样测准（≤0.1°） ----
        {
            PixImage im = mkImg(800, 1000, kWhite);
            for (int y : {150, 350, 550, 750}) fillRect(im, 100, y, 600, 6, kBlack);
            RotateImageCW(im, 0.7);
            auto g = grayOf(im);
            double det = DetectSkewDeg(g, im.w, im.h);
            Check(std::fabs(det - 0.7) <= 0.1, "pipe skew: detects +0.7deg within 0.1");
            RotateImageCW(im, -det);
            auto g2 = grayOf(im);
            Check(std::fabs(DetectSkewDeg(g2, im.w, im.h)) <= 0.1, "pipe skew: 0.7deg residual <= 0.1");
        }

        // ---- 照度修正：线性光照渐变下背景方差显著下降、文字对比保留 ----
        {
            PixImage im = mkImg(1000, 800, kWhite);
            for (int y = 0; y < im.h; ++y)
                for (int x = 0; x < im.w; ++x) {
                    int v = 235 - x * 120 / im.w;
                    im.At(x, y) = MakeRGB(v, v, v);
                }
            for (int y : {200, 400, 600}) fillRect(im, 150, y, 700, 18, MakeRGB(30, 30, 30));
            auto colStd = [&](const PixImage& a) {
                // 顶部无字条带 y=10..40 的列均值标准差
                std::vector<double> means;
                for (int x = 0; x < a.w; x += 10) {
                    double s = 0;
                    for (int y = 10; y < 40; ++y) s += GrayOf(a.At(x, y));
                    means.push_back(s / 30);
                }
                double m = 0;
                for (double v : means) m += v;
                m /= means.size();
                double var = 0;
                for (double v : means) var += (v - m) * (v - m);
                return std::sqrt(var / means.size());
            };
            double before = colStd(im);
            IllumCorrect(im, 100);
            double after = colStd(im);
            Check(before > 25.0 && after < before * 0.35, "pipe illum: bg variance collapses");
            Check(GrayOf(im.At(500, 209)) < 90, "pipe illum: text stays dark");
            Check(GrayOf(im.At(990, 20)) > 150, "pipe illum: dark side lifted");
        }
        // ---- 照度回归：平白纸面不被拉灰（目标电平取纸面分位而非均值） ----
        {
            PixImage im = mkImg(400, 400, kWhite);
            fillRect(im, 50, 180, 300, 20, MakeRGB(30, 30, 30)); // 一行文字
            IllumCorrect(im, 100);
            Check(GrayOf(im.At(200, 40)) >= 250 && GrayOf(im.At(30, 380)) >= 250,
                  "pipe illum: flat paper stays white");
            Check(GrayOf(im.At(200, 190)) < 90, "pipe illum: flat paper text stays dark");
        }

        // ---- 裁边：黑框 + 内容框，边界落在内容框 ±6px ----
        {
            PixImage im = mkImg(800, 1000, kWhite);
            fillRect(im, 0, 0, 800, 40, kBlack);
            fillRect(im, 0, 960, 800, 40, kBlack);
            fillRect(im, 0, 0, 40, 1000, kBlack);
            fillRect(im, 760, 0, 40, 1000, kBlack);
            for (int y : {300, 500, 680}) fillRect(im, 200, y, 401, 21, kBlack);
            auto g = grayOf(im);
            int x = 0, y = 0, cw = 0, ch = 0;
            Check(DetectContentBox(g, im.w, im.h, x, y, cw, ch), "pipe crop: box found");
            Check(std::abs(x - 200) <= 6 && std::abs(y - 300) <= 6 && std::abs(x + cw - 601) <= 6 &&
                      std::abs(y + ch - 701) <= 6,
                  "pipe crop: box within +-6px of content");
            // 经全管线（边距 0）裁后尺寸 ≈ 内容框
            PageAnalysis ana = AnalyzePage(im);
            PipeParams pp;
            pp.crop = true;
            pp.cropMarginPct = 0;
            PixImage cp = im;
            ApplyPipe(cp, pp, &ana);
            Check(std::abs(cp.w - cw) <= 8 && std::abs(cp.h - ch) <= 8, "pipe crop: ApplyPipe dims");
        }

        // ---- 去噪：孤立噪点清零、文字笔画不断裂 ----
        {
            PixImage im = mkImg(400, 400, kWhite);
            fillRect(im, 100, 200, 201, 6, kBlack); // 笔画：201×6
            long strokeArea = 201 * 6;
            std::vector<std::pair<int, int>> noise;
            for (int i = 0; i < 30; ++i) {
                int nx = 20 + (i * 67) % 360, ny = 20 + (i * 41) % 150;
                im.At(nx, ny) = kBlack;
                noise.push_back({nx, ny});
            }
            fillRect(im, 320, 320, 2, 2, kBlack); // 2×2 噪点块（面积 4）
            Despeckle(im, 4);
            long dark = 0;
            for (uint32_t c : im.px)
                if (GrayOf(c) < 128) ++dark;
            Check(std::labs(dark - strokeArea) <= strokeArea * 0.02, "pipe despeckle: noise gone, stroke intact");
            Check(GrayOf(im.At(noise[0].first, noise[0].second)) > 200, "pipe despeckle: single px cleaned");
            Check(GrayOf(im.At(200, 203)) < 60, "pipe despeckle: stroke core stays");
        }

        // ---- 双页分割：中缝检出 ±8px、两半内容正确 ----
        {
            PixImage im = mkImg(1000, 700, kWhite);
            for (int y : {100, 300, 500}) {
                fillRect(im, 80, y, 341, 16, kBlack);
                fillRect(im, 580, y, 341, 16, kBlack);
            }
            fillRect(im, 488, 0, 25, 700, MakeRGB(90, 90, 90)); // 中缝阴影带
            auto g = grayOf(im);
            int spine = DetectSpineX(g, im.w, im.h);
            Check(spine >= 492 && spine <= 508, "pipe split: spine within +-8px");
            PixImage left = SplitHalf(im, spine, true);
            PixImage right = SplitHalf(im, spine, false);
            Check(left.w + right.w == im.w && left.h == im.h, "pipe split: halves tile the page");
            Check(GrayOf(left.At(200, 108)) < 60, "pipe split: left half has left text");
            Check(GrayOf(right.At(700 - spine, 108)) < 60, "pipe split: right half has right text");
            Check(GrayOf(right.At(40, 108)) > 200, "pipe split: right half starts past spine");
        }

        // ---- 强制透明：纸白 alpha≈0、墨 alpha≈255 ----
        {
            PixImage im = mkImg(200, 200, kWhite);
            fillRect(im, 50, 50, 100, 100, kBlack);
            im.At(10, 190) = MakeRGB(128, 128, 128);
            ForceAlpha(im);
            Check((im.At(10, 10) >> 24) == 0, "pipe alpha: paper -> 0");
            Check((im.At(100, 100) >> 24) == 255, "pipe alpha: ink -> 255");
            int mid = im.At(10, 190) >> 24;
            Check(mid > 60 && mid < 200, "pipe alpha: mid gray partial");
        }

        // ---- 二值化：输出纯黑白、渐变背景下文字仍判黑 ----
        {
            PixImage im = mkImg(600, 400, kWhite);
            for (int y = 0; y < im.h; ++y)
                for (int x = 0; x < im.w; ++x) {
                    int v = 205 - x * 65 / im.w;
                    im.At(x, y) = MakeRGB(v, v, v);
                }
            fillRect(im, 100, 180, 400, 20, MakeRGB(60, 60, 60));
            BinarizeAdaptive(im, 25, 12);
            bool pure = true;
            for (uint32_t c : im.px) {
                int v = GrayOf(c);
                if (v != 0 && v != 255) pure = false;
            }
            Check(pure, "pipe binarize: output strictly 0/255");
            Check(GrayOf(im.At(300, 190)) == 0, "pipe binarize: text black");
            Check(GrayOf(im.At(590, 20)) == 255, "pipe binarize: dim bg still white");
        }

        // ---- BCG / USM 基础数值 ----
        {
            PixImage im = mkImg(64, 64, MakeRGB(100, 100, 100));
            ApplyBcg(im, 0, 0, 100);
            Check(GrayOf(im.At(5, 5)) == 100, "pipe bcg: neutral is identity");
            ApplyBcg(im, 50, 0, 100);
            Check(GrayOf(im.At(5, 5)) > 140, "pipe bcg: brightness lifts");
            PixImage im2 = mkImg(64, 64, MakeRGB(64, 64, 64));
            ApplyBcg(im2, 0, 0, 200);
            Check(GrayOf(im2.At(5, 5)) > 110, "pipe bcg: gamma 2 brightens mids");
            PixImage edge = mkImg(200, 100, MakeRGB(200, 200, 200));
            fillRect(edge, 100, 0, 100, 100, MakeRGB(100, 100, 100));
            SharpenUsm(edge, 100, 2);
            Check(GrayOf(edge.At(99, 50)) > 200 && GrayOf(edge.At(100, 50)) < 100,
                  "pipe usm: edge overshoot both sides");
        }

        // ---- 全管线集成：倾斜+渐变夹具走拍照书预设，纠斜残差达标且不崩 ----
        {
            PixImage im = mkImg(800, 1000, kWhite);
            for (int y = 0; y < im.h; ++y)
                for (int x = 0; x < im.w; ++x) {
                    int v = 240 - x * 60 / im.w;
                    im.At(x, y) = MakeRGB(v, v, v);
                }
            for (int y : {150, 350, 550, 750}) fillRect(im, 100, y, 600, 6, kBlack);
            RotateImageCW(im, 1.8);
            PixImage ana = DownscaleTo(im, 1200);
            PageAnalysis an = AnalyzePage(ana);
            Check(an.valid && std::fabs(an.skewDeg - 1.8) <= 0.1, "pipe e2e: analysis within 0.1deg");
            ApplyPipe(im, PipePresetPhoto(), &an);
            auto g = grayOf(im);
            Check(std::fabs(DetectSkewDeg(g, im.w, im.h)) <= 0.1, "pipe e2e: photo preset deskews to <=0.1");
            Check(!im.Empty() && im.w > 400 && im.h > 400, "pipe e2e: output sane dims");
        }

        // ---- 稠密文字页（v1.0.0 卡死回归夹具）：分析/全管线必须有界收敛 ----
        // 2026-12-04 真机 P0：357 页密排文字书开启图像处理卡死（根因在 GUI 侧
        // 布局逐页现算分析，已改异步通道+布局偷看缓存，见 main.cpp 管线段）。
        // 算法层在此锁定：密排页的纠斜/内容框/中缝检测与两套预设全管线都必须
        // 正常返回且口径 sane，不许在病态密排输入上不收敛。页图按分析尺寸
        // （1000x1414）合成：行行字块密排、带正文版心边距。
        {
            PixImage im = mkImg(1000, 1414, MakeRGB(248, 248, 248));
            for (int y = 70; y + 17 < 1414 - 70; y += 27) {
                int x = 64;
                int lineEnd = 1000 - 64 - ((y * 37) % 180);
                while (x + 15 < lineEnd) {
                    fillRect(im, x, y, 15, 17, MakeRGB(30, 30, 30));
                    x += 21;
                }
            }
            PageAnalysis an = AnalyzePage(im);
            Check(an.valid, "pipe dense: analysis valid on dense text page");
            Check(std::fabs(an.skewDeg) <= 0.3, "pipe dense: upright page skew ~0");
            Check(an.hasCrop && an.cropX >= 40 && an.cropX <= 90 && an.cropW >= 780,
                  "pipe dense: content box hugs text block");
            PixImage cp = im;
            ApplyPipe(cp, PipePresetPrint(), &an);
            Check(!cp.Empty() && cp.w < im.w && cp.h < im.h,
                  "pipe dense: print preset crops and survives");
            PixImage tx = im;
            ApplyPipe(tx, PipePresetText(), &an);
            bool pure = true;
            for (uint32_t c : tx.px) {
                int v = GrayOf(c);
                if (v != 0 && v != 255) pure = false;
            }
            Check(pure, "pipe dense: text preset binarizes dense page");
        }

        // ---- v1.1.0 引导滤波锐化：强边无光晕（不越局部极值）、软边变陡、平坦区噪点不放大 ----
        {
            // 硬阶跃边：输出被钳制在局部 min/max 内 —— 亮侧不超 200、暗侧不低 100（USM 在此必过冲）
            PixImage edge = mkImg(200, 100, MakeRGB(200, 200, 200));
            fillRect(edge, 100, 0, 100, 100, MakeRGB(100, 100, 100));
            SharpenGuided(edge, 150, 2);
            int mx = 0, mn = 255;
            for (uint32_t c : edge.px) {
                int v = GrayOf(c);
                mx = std::max(mx, v);
                mn = std::min(mn, v);
            }
            Check(mx <= 200 && mn >= 100, "pipe guided: step edge has NO halo overshoot");
            Check(GrayOf(edge.At(99, 50)) == 200 && GrayOf(edge.At(100, 50)) == 100,
                  "pipe guided: step edge stays crisp");
            // 软边（S 形/erf 曲线，真实扫描笔画边的形状）：锐化后斜率变陡
            // （亮肩更亮、暗肩更暗），但仍不越界。注：完美线性斜坡在任何对称
            // 核下细节恒为零——USM 是靠斜坡两端的过冲（即光晕）显得变陡，
            // 无光晕锐化只对带曲率的真实边缘起作用，故夹具用 S 形边。
            PixImage ramp = mkImg(200, 100, MakeRGB(200, 200, 200));
            for (int x = 0; x < 200; ++x) {
                double t = 1.0 / (1.0 + std::exp((x - 100) / 1.6));
                int v = 100 + static_cast<int>(100 * t + 0.5);
                for (int y = 0; y < 100; ++y) ramp.At(x, y) = MakeRGB(v, v, v);
            }
            int before98 = GrayOf(ramp.At(98, 50)), before102 = GrayOf(ramp.At(102, 50));
            SharpenGuided(ramp, 150, 2);
            Check(GrayOf(ramp.At(98, 50)) > before98 && GrayOf(ramp.At(102, 50)) < before102,
                  "pipe guided: soft edge steepens");
            int mx2 = 0, mn2 = 255;
            for (uint32_t c : ramp.px) {
                int v = GrayOf(c);
                mx2 = std::max(mx2, v);
                mn2 = std::min(mn2, v);
            }
            Check(mx2 <= 200 && mn2 >= 100, "pipe guided: soft edge still halo-free");
            // 平坦纸面 + ±2 噪点：coring 应把小细节归零，噪点不被放大
            PixImage flat = mkImg(160, 160, MakeRGB(210, 210, 210));
            for (int y = 0; y < 160; ++y)
                for (int x = 0; x < 160; ++x) {
                    int v = 210 + ((x * 31 + y * 17) % 5) - 2;
                    flat.At(x, y) = MakeRGB(v, v, v);
                }
            SharpenGuided(flat, 200, 2);
            int dev = 0;
            for (uint32_t c : flat.px) dev = std::max(dev, std::abs(GrayOf(c) - 210));
            Check(dev <= 3, "pipe guided: paper noise not amplified (coring)");
        }

        // ---- v1.1.0 CLAHE：低对比页对比拉开、均匀页近恒等、输出不越界 ----
        {
            PixImage uni = mkImg(300, 300, MakeRGB(128, 128, 128));
            ApplyClahe(uni, 2.0);
            Check(std::abs(GrayOf(uni.At(150, 150)) - 128) <= 2, "pipe clahe: uniform ~identity");
            PixImage low = mkImg(400, 400, MakeRGB(150, 150, 150));
            for (int y = 0; y < 400; ++y)
                for (int x = 0; x < 400; ++x) {
                    int v = 130 + x * 40 / 400; // 130..170 的窄带发灰渐变
                    low.At(x, y) = MakeRGB(v, v, v);
                }
            fillRect(low, 100, 180, 200, 20, MakeRGB(110, 110, 110));
            int spanBefore = GrayOf(low.At(390, 20)) - GrayOf(low.At(10, 20));
            ApplyClahe(low, 2.0);
            int spanAfter = GrayOf(low.At(390, 20)) - GrayOf(low.At(10, 20));
            Check(spanAfter > spanBefore + 15, "pipe clahe: faded page contrast expands");
            bool inRange = true;
            for (uint32_t c : low.px) {
                int v = GrayOf(c);
                if (v < 0 || v > 255) inRange = false;
            }
            Check(inRange, "pipe clahe: output in range");
        }

        // ---- v1.1.0 去网纹：周期网点被压掉、低频块（文字）保留 ----
        {
            PixImage ht = mkImg(240, 240, MakeRGB(255, 255, 255));
            for (int y = 0; y < 240; ++y)
                for (int x = 0; x < 240; ++x) {
                    int v = ((x / 2) + (y / 2)) % 2 ? 170 : 255; // 周期 4px 的网屏点阵
                    ht.At(x, y) = MakeRGB(v, v, v);
                }
            fillRect(ht, 60, 100, 120, 24, MakeRGB(30, 30, 30)); // 低频文字块
            auto hfEnergy = [](const PixImage& im) {
                long s = 0;
                for (int y = 0; y < im.h; ++y)
                    for (int x = 1; x < im.w; ++x)
                        s += std::abs(GrayOf(im.At(x, y)) - GrayOf(im.At(x - 1, y)));
                return s;
            };
            long e0 = hfEnergy(ht);
            Descreen(ht);
            long e1 = hfEnergy(ht);
            Check(e1 < e0 / 3, "pipe descreen: halftone high-frequency energy collapses");
            Check(GrayOf(ht.At(120, 112)) < 90, "pipe descreen: solid block survives");
        }

        // ---- v1.1.0 参数往返：v2 串含新键、v1 旧串可解析（新项缺省关）、预设口径 ----
        {
            PipeParams pp;
            Check(PipeParams::Parse(PipePresetPrint().Signature(), pp) && pp == PipePresetPrint(),
                  "pipe v2: print preset round-trip (clahe on)");
            Check(PipePresetPrint().clahe && !PipePresetPhoto().clahe && !PipePresetText().clahe,
                  "pipe v2: clahe default only in print preset");
            PipeParams legacy;
            Check(PipeParams::Parse("v1;il=0;is=100;ds=1;dm=0;cr=1;cm=2;dp=1;dz=4;sh=1;ua=60;"
                                    "ur=2;bn=0;bw=25;bo=12;br=0;ct=0;gm=100;sp=0;so=0;fa=0",
                                    legacy) &&
                      !legacy.clahe && !legacy.descreen && legacy.sharpen,
                  "pipe v2: legacy v1 string parses, new ops default off");
            // 全管线（开 CLAHE+去网纹+引导锐化）在密排夹具上有界返回、口径 sane
            PixImage im = mkImg(400, 560, MakeRGB(235, 235, 235));
            for (int y = 40; y + 12 < 520; y += 24)
                for (int x = 36; x + 12 < 360; x += 18) fillRect(im, x, y, 12, 12, MakeRGB(40, 40, 40));
            PipeParams all = PipePresetPrint();
            all.descreen = true;
            ApplyPipe(im, all, nullptr);
            Check(!im.Empty() && im.w == 400 && im.h == 560, "pipe v2: full pipeline bounded on dense page");
        }

        // ---- v1.3.0 签名 v3：往返、v2 旧串兼容（墨色缺省关）、预设口径 ----
        {
            PipeParams pp;
            Check(PipeParams::Parse(PipePresetPrint().Signature(), pp) && pp == PipePresetPrint(),
                  "pipe v130: v3 print preset round-trip (ink on)");
            Check(PipePresetPrint().Signature().rfind("v5;", 0) == 0,
                  "pipe v130: signature emits current version (v3 at v1.3.0, v4 at v1.4.0, v5 since tones branch)");
            PipeParams legacy;
            Check(PipeParams::Parse("v2;il=0;is=100;ds=1;dm=0;cr=1;cm=2;dp=1;dz=4;sh=1;ua=60;"
                                    "ur=2;cl=1;cc=20;dn=0;bn=0;bw=25;bo=12;br=0;ct=0;gm=100;sp=0;"
                                    "so=0;fa=0",
                                    legacy) &&
                      !legacy.ink && legacy.clahe,
                  "pipe v130: legacy v2 string parses, ink defaults off");
            Check(PipePresetPrint().ink && PipePresetPhoto().ink && !PipePresetText().ink,
                  "pipe v130: ink on in print/photo presets, off in text");
        }

        // ---- v1.3.0 墨色加深：墨芯拉向 ~34、透印推高、铅笔/纸面基本不动、只动亮度 ----
        {
            PixImage im = mkImg(600, 800, MakeRGB(250, 250, 250));
            fillRect(im, 60, 100, 480, 22, MakeRGB(95, 95, 95));   // 灰字行（墨芯 ~95）
            fillRect(im, 60, 200, 480, 22, MakeRGB(95, 95, 95));
            fillRect(im, 60, 300, 480, 3, MakeRGB(185, 185, 185)); // 铅笔线（中段）
            fillRect(im, 60, 400, 480, 22, MakeRGB(228, 228, 228));// 透印影（纸面下 ~22）
            InkDeepen(im, 70);
            Check(GrayOf(im.At(300, 111)) <= 55, "pipe v130 ink: gray text core deepened toward ~34-45");
            Check(GrayOf(im.At(300, 301)) >= 168, "pipe v130 ink: pencil line largely preserved");
            Check(GrayOf(im.At(300, 411)) >= 240, "pipe v130 ink: show-through pushed toward paper");
            Check(GrayOf(im.At(30, 30)) >= 248, "pipe v130 ink: paper stays white");
            // 只动亮度：彩色像素 RGB 等量位移（色度不变）
            PixImage col = mkImg(200, 200, MakeRGB(240, 235, 225));
            fillRect(col, 40, 40, 120, 60, MakeRGB(120, 90, 60)); // 棕色块（彩色墨）
            uint32_t before = col.At(100, 70);
            InkDeepen(col, 80);
            uint32_t after = col.At(100, 70);
            int dr = (int)((after >> 16) & 0xFF) - (int)((before >> 16) & 0xFF);
            int dg = (int)((after >> 8) & 0xFF) - (int)((before >> 8) & 0xFF);
            int db = (int)(after & 0xFF) - (int)(before & 0xFF);
            Check(dr == dg && dg == db && dr < 0, "pipe v130 ink: luminance-only shift (hue preserved)");
        }

        // ---- v1.3.0 墨色×二值化互斥：二值化开时墨色跳过（输出仍纯二值） ----
        {
            PixImage im = mkImg(400, 400, MakeRGB(240, 240, 240));
            fillRect(im, 60, 180, 280, 20, MakeRGB(90, 90, 90));
            PipeParams p;
            p.binarize = true;
            p.ink = true;
            p.inkStrength = 100;
            ApplyPipe(im, p, nullptr);
            bool pure = true;
            for (uint32_t c : im.px) {
                int g = GrayOf(c);
                if (g != 0 && g != 255) pure = false;
            }
            Check(pure, "pipe v130: ink skipped under binarize (pure 0/255)");
        }

        // ---- v1.3.0 图像区保护：大面积暗区豁免平场/墨色，正文照常加深 ----
        {
            PixImage im = mkImg(800, 600, MakeRGB(248, 248, 248));
            fillRect(im, 40, 80, 340, 440, MakeRGB(55, 55, 55));      // 照片区（黑底）
            fillRect(im, 120, 260, 120, 24, MakeRGB(210, 210, 210));  // 照片内标注
            for (int y : {120, 220, 320, 420})
                fillRect(im, 440, y, 320, 20, MakeRGB(110, 110, 110)); // 正文灰字
            std::vector<uint8_t> mask;
            ComputeImageProtectMask(im, mask);
            Check(mask[static_cast<size_t>(300) * 800 + 200] > 200,
                  "pipe v130 mask: photo interior protected");
            Check(mask[static_cast<size_t>(130) * 800 + 600] < 60,
                  "pipe v130 mask: text area unprotected");
            PixImage cp = im;
            PipeParams p;
            p.illum = true;
            p.illumStrength = 100;
            p.ink = true;
            p.inkStrength = 80;
            p.sharpen = true;
            ApplyPipe(cp, p, nullptr);
            Check(std::abs(GrayOf(cp.At(200, 480)) - 55) <= 8,
                  "pipe v130 mask: photo black stays black under illum+ink");
            Check(GrayOf(cp.At(600, 130)) < 80, "pipe v130 mask: body text still deepened");
        }

        // ---- v1.4.1 照片区保护推广：亮彩色/灰阶连续色调照片入掩膜，
        // 彩色标题文字与灰纸文字页不误保护；Judy 参数端到端验收 ----
        {
            auto mkNoise = [](uint32_t seed) {
                return [seed]() mutable {
                    seed = seed * 1664525u + 1013904223u;
                    return static_cast<int>((seed >> 16) % 11) - 5;  // -5..5
                };
            };
            // (a) 亮彩色照片（天空渐变+噪声）+ 正文
            PixImage im = mkImg(800, 600, MakeRGB(248, 248, 248));
            auto rnd = mkNoise(12345);
            for (int y = 80; y < 520; ++y)
                for (int x = 40; x < 380; ++x) {
                    double t = (y - 80) / 440.0;
                    im.At(x, y) = MakeRGB(150 + static_cast<int>(60 * t) + rnd(),
                                          195 + static_cast<int>(40 * t) + rnd(),
                                          245 - static_cast<int>(25 * t) + rnd());
                }
            for (int y : {120, 220, 320, 420})
                fillRect(im, 440, y, 320, 20, MakeRGB(110, 110, 110));
            std::vector<uint8_t> mask;
            ComputeImageProtectMask(im, mask);
            Check(mask[static_cast<size_t>(300) * 800 + 200] > 200,
                  "pipe v141 mask: bright color photo protected");
            Check(mask[static_cast<size_t>(130) * 800 + 600] < 60,
                  "pipe v141 mask: text area unprotected (color photo page)");
            PixImage cp = im;
            PipeParams p;
            p.ink = true;
            p.inkStrength = 70;
            p.clahe = true;
            p.claheClip10 = 20;
            ApplyPipe(cp, p, nullptr);
            uint32_t before = im.At(200, 300), after = cp.At(200, 300);
            Check(std::abs(static_cast<int>((after >> 16) & 0xFF) -
                           static_cast<int>((before >> 16) & 0xFF)) <= 8 &&
                      std::abs(static_cast<int>((after >> 8) & 0xFF) -
                               static_cast<int>((before >> 8) & 0xFF)) <= 8 &&
                      std::abs(static_cast<int>(after & 0xFF) -
                               static_cast<int>(before & 0xFF)) <= 8,
                  "pipe v141: photo pixel near-unchanged under ink70+clahe");
            Check(GrayOf(cp.At(600, 130)) < 95,
                  "pipe v141: body text still deepened under ink70+clahe");
        }
        {
            // (b) 灰阶连续色调照片（无饱和，靠 fracMid+非双峰入掩膜）
            PixImage im = mkImg(800, 600, MakeRGB(248, 248, 248));
            uint32_t seedB = 777;
            auto rnd = [&seedB]() {
                seedB = seedB * 1664525u + 1013904223u;
                return static_cast<int>((seedB >> 16) % 11) - 5;
            };
            for (int y = 80; y < 520; ++y)
                for (int x = 40; x < 380; ++x) {
                    int v = 90 + (x + y) * 100 / 860 + rnd();
                    im.At(x, y) = MakeRGB(v, v, v);
                }
            for (int y : {120, 220, 320, 420})
                fillRect(im, 440, y, 320, 20, MakeRGB(110, 110, 110));
            std::vector<uint8_t> mask;
            ComputeImageProtectMask(im, mask);
            Check(mask[static_cast<size_t>(300) * 800 + 200] > 200,
                  "pipe v141 mask: gray continuous-tone photo protected");
            Check(mask[static_cast<size_t>(130) * 800 + 600] < 60,
                  "pipe v141 mask: text area unprotected (gray photo page)");
        }
        {
            // (c) 彩色标题文字（青色细笔画，块级饱和/中间调占比低）不保护
            PixImage im = mkImg(800, 600, MakeRGB(248, 248, 248));
            for (int x = 420; x < 780; x += 12)
                fillRect(im, x, 80, 3, 300, MakeRGB(25, 178, 173));
            std::vector<uint8_t> mask;
            ComputeImageProtectMask(im, mask);
            Check(mask[static_cast<size_t>(230) * 800 + 600] < 60,
                  "pipe v141 mask: teal text strokes not protected");
        }
        {
            // (d) 灰纸文字页（纸 190±6、墨 70）：纸块连通整页，靠包围盒
            // 双峰密度否决，整页不保护（墨色收益不丢）
            PixImage im = mkImg(800, 600, MakeRGB(190, 190, 190));
            uint32_t seedD = 999;
            auto rnd = [&seedD]() {
                seedD = seedD * 1664525u + 1013904223u;
                return static_cast<int>((seedD >> 16) % 13) - 6;
            };
            for (auto& px : im.px) {
                int v = 190 + rnd();
                px = MakeRGB(v, v, v);
            }
            for (int y : {100, 200, 300, 400, 500})
                fillRect(im, 60, y, 680, 22, MakeRGB(70, 70, 70));
            std::vector<uint8_t> mask;
            ComputeImageProtectMask(im, mask);
            Check(mask[static_cast<size_t>(160) * 800 + 400] < 60,
                  "pipe v141 mask: gray-paper page not protected (paper point)");
            Check(mask[static_cast<size_t>(110) * 800 + 400] < 60,
                  "pipe v141 mask: gray-paper page not protected (ink row)");
        }

        // ---- v1.3.0 中缝专项：窄幅竖直暗带被列剖面通道拉平 ----
        {
            PixImage im = mkImg(1000, 700, MakeRGB(250, 250, 250));
            for (int y = 0; y < im.h; ++y)
                for (int x = 460; x < 540; ++x) {
                    int d = std::min(x - 460, 540 - x); // 三角剖面：中缝最深 175
                    int v = 175 + d * 2;
                    im.At(x, y) = MakeRGB(v, v, v);
                }
            for (int y : {150, 350, 550}) fillRect(im, 100, y, 800, 18, MakeRGB(40, 40, 40));
            IllumCorrect(im, 100);
            Check(GrayOf(im.At(500, 60)) >= 232, "pipe v130 illum: gutter band paper flattened");
            Check(GrayOf(im.At(200, 60)) >= 240, "pipe v130 illum: normal paper untouched");
        }

        // ---- v1.3.0 裁边稳健化：渐变软阴影带被剥、页域带出、边距不回吃黑带 ----
        {
            PixImage im = mkImg(800, 1000, kWhite);
            for (int y = 880; y < 1000; ++y) { // 底部渐变阴影带 200→25
                int v = 200 - (y - 880) * 175 / 120;
                fillRect(im, 0, y, 800, 1, MakeRGB(v, v, v));
            }
            for (int y : {200, 400, 600}) fillRect(im, 150, y, 500, 20, kBlack);
            fillRect(im, 380, 830, 40, 16, kBlack); // 页码（阴影带上方）
            auto g = grayOf(im);
            int x = 0, y = 0, cw = 0, ch = 0, rx = 0, ry = 0, rw = 0, rh = 0;
            Check(DetectContentBoxR(g, im.w, im.h, x, y, cw, ch, &rx, &ry, &rw, &rh),
                  "pipe v130 crop: box found over shadow band");
            Check(y + ch <= 880 + 6 && y + ch >= 846 - 6,
                  "pipe v130 crop: box bottom stops at shadow band, page number kept");
            Check(ry + rh <= 880 + 6, "pipe v130 crop: page region excludes shadow band");
            // 全管线（边距 5%）：裁后底行不得是阴影带
            PageAnalysis ana = AnalyzePage(im);
            PipeParams pp;
            pp.crop = true;
            pp.cropMarginPct = 5;
            PixImage cp = im;
            ApplyPipe(cp, pp, &ana);
            Check(GrayOf(cp.At(cp.w / 2, cp.h - 2)) > 200,
                  "pipe v130 crop: margin does not re-enter shadow band");
        }

        // ---- v1.3.0 对称裁切：内容靠右缘时裁后宽度保全（旧口径会被钳窄） ----
        {
            PixImage im = mkImg(1000, 800, kWhite);
            for (int y : {200, 400, 600}) fillRect(im, 400, y, 570, 20, kBlack); // 内容 400..970
            PageAnalysis ana = AnalyzePage(im);
            PipeParams pp;
            pp.crop = true;
            pp.cropMarginPct = 2;
            PixImage cp = im;
            ApplyPipe(cp, pp, &ana);
            Check(cp.w == 570 + 2 * 20, "pipe v130 crop: symmetric window keeps full width at edge");
            Check(GrayOf(cp.At(cp.w - 21, 26)) < 90, "pipe v130 crop: right-edge content intact");
        }

        // ---- v1.3.0 去毛刺：单像素凸刺去、1px 直线/3×3 点保留、单像素缺口补 ----
        {
            PixImage im = mkImg(300, 300, kWhite);
            fillRect(im, 50, 100, 200, 4, kBlack);          // 粗笔画 200×4
            im.At(150, 99) = kBlack;                        // 笔画直边上 1px 凸点（邻居成一侧整排）
            fillRect(im, 50, 180, 200, 1, kBlack);          // 1px 水平直线（须保留，含端点）
            im.At(150, 179) = kBlack;                       // 1px 直线边上凸点（同判据去除）
            fillRect(im, 60, 240, 3, 3, kBlack);            // 3×3 点（标点，须保留）
            im.At(120, 101) = kWhite;                       // 粗笔画内 1px 缺口（须补）
            DeburrBinary(im);
            Check(GrayOf(im.At(150, 99)) == 255, "pipe v130 deburr: 1px spur removed");
            Check(GrayOf(im.At(150, 179)) == 255, "pipe v130 deburr: spur on thin line removed");
            Check(GrayOf(im.At(150, 180)) == 0 && GrayOf(im.At(60, 180)) == 0 &&
                      GrayOf(im.At(249, 180)) == 0,
                  "pipe v130 deburr: 1px straight line survives");
            Check(GrayOf(im.At(61, 241)) == 0, "pipe v130 deburr: 3x3 dot survives");
            Check(GrayOf(im.At(120, 101)) == 0, "pipe v130 deburr: 1px notch filled");
            Check(GrayOf(im.At(100, 101)) == 0, "pipe v130 deburr: thick stroke intact");
            // 非二值图：自检跳过（像素不变）
            PixImage gr = mkImg(100, 100, MakeRGB(200, 200, 200));
            gr.At(50, 50) = MakeRGB(30, 30, 30);
            PixImage gr0 = gr;
            DeburrBinary(gr);
            Check(gr.px == gr0.px, "pipe v130 deburr: non-binary image untouched");
        }

        // ---- v1.3.0 锐化 JPEG 块噪守护：块状伪影不被细带显著放大 ----
        {
            PixImage im = mkImg(400, 400, MakeRGB(250, 250, 250));
            for (int by = 0; by < 400; by += 8)
                for (int bx = 0; bx < 400; bx += 8) {
                    int v = 250 + (((bx / 8) + (by / 8)) % 2 ? 5 : -5); // 8px 块 ±5 伪影
                    fillRect(im, bx, by, 8, 8, MakeRGB(v, v, v));
                }
            fillRect(im, 60, 180, 280, 20, MakeRGB(60, 60, 60)); // 文字行
            auto paperNoise = [](const PixImage& a) {
                double s = 0;
                long n = 0;
                for (int y = 20; y < 120; ++y)
                    for (int x = 21; x < 380; ++x) {
                        s += std::abs(GrayOf(a.At(x, y)) - GrayOf(a.At(x - 1, y)));
                        ++n;
                    }
                return s / n;
            };
            double n0 = paperNoise(im);
            SharpenGuided(im, 60, 2);
            double n1 = paperNoise(im);
            Check(n1 <= n0 * 1.8 + 0.5, "pipe v130 sharpen: JPEG block noise not amplified");
            Check(GrayOf(im.At(200, 190)) < 70, "pipe v130 sharpen: text stays solid");
        }

        // ---- 缩小：尺寸与均值 ----
        {
            PixImage im = mkImg(800, 600, MakeRGB(120, 130, 140));
            PixImage sm = DownscaleTo(im, 400);
            Check(sm.w == 400 && sm.h == 300, "pipe downscale: dims");
            Check(GrayOf(sm.At(10, 10)) == GrayOf(MakeRGB(120, 130, 140)), "pipe downscale: uniform preserved");
        }

        // ---- 单页处理耗时实测（INFO，非断言）：预取窗口大小/工作线程数的取舍依据 ----
        {
            PixImage im = mkImg(1000, 1414, MakeRGB(248, 248, 248));
            for (int y = 70; y + 17 < 1414 - 70; y += 27) {
                int x = 64;
                int lineEnd = 1000 - 64 - ((y * 37) % 180);
                while (x + 15 < lineEnd) {
                    fillRect(im, x, y, 15, 17, MakeRGB(30, 30, 30));
                    x += 21;
                }
            }
            using clk = std::chrono::steady_clock;
            auto t0 = clk::now();
            PageAnalysis an = AnalyzePage(im);
            auto t1 = clk::now();
            PixImage cp = im;
            ApplyPipe(cp, PipePresetPrint(), &an);
            auto t2 = clk::now();
            PixImage cp2 = im;
            PipeParams all = PipePresetPrint();
            all.descreen = true;
            ApplyPipe(cp2, all, &an);
            auto t3 = clk::now();
            auto ms = [](auto a, auto b) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
            };
            std::printf("INFO pipe perf: 1000x1414 dense page analyze=%lldms apply(print v1.3.0)=%lldms "
                        "apply(print+descreen)=%lldms\n",
                        (long long)ms(t0, t1), (long long)ms(t1, t2), (long long)ms(t2, t3));
            Check(an.valid, "pipe perf: fixture analysis valid");
        }

        // ---- 预设存储（按书/缺省）往返 ----
        {
            wchar_t tmpDir[MAX_PATH];
            GetTempPathW(MAX_PATH, tmpDir);
            std::wstring ini = std::wstring(tmpDir) + L"uvz_pipe_test.ini";
            DeleteFileW(ini.c_str());
            std::string sig = PipePresetPhoto().Signature();
            Check(LoadPipePresetForBook(ini, L"D:\\x.uvz").empty(), "pipe store: no preset -> empty");
            SavePipePresetForBook(ini, L"D:\\x.uvz", sig);
            SavePipePresetForBook(ini, L"D:\\y.uvz", PipePresetText().Signature());
            Check(LoadPipePresetForBook(ini, L"D:\\x.uvz") == sig, "pipe store: per-book round-trip");
            Check(LoadPipePresetForBook(ini, L"D:\\y.uvz") != sig, "pipe store: per-book isolation");
            Check(LoadPipeDefault(ini).empty(), "pipe store: no default -> empty");
            SavePipeDefault(ini, sig);
            Check(LoadPipeDefault(ini) == sig, "pipe store: default round-trip");
            DeleteFileW(ini.c_str());
        }

        // ---- ExportPdfFromImages：备好页图 + 大纲 -> 合法 PDF ----
        {
            std::wstring openErr;
            auto book = OpenBook(uvzPath, openErr);
            Check(book != nullptr, "pipe pdf: reopen test book");
            if (book) {
                std::vector<PdfPageImage> pages;
                for (int i = 0; i < 3 && i < static_cast<int>(book->pages.size()); ++i) {
                    std::vector<uint8_t> bytes;
                    Check(book->ReadPage(static_cast<size_t>(i), bytes), "pipe pdf: read raw page");
                    PdfPageImage pi;
                    pi.jpeg = bytes;
                    pi.info.dpiX = pi.info.dpiY = 300.0;
                    pages.push_back(std::move(pi));
                }
                std::vector<PdfOutlineItem> outline = {{L"第一章", 1, 0}, {L"附录", 1, 2}};
                wchar_t tmpDir[MAX_PATH];
                GetTempPathW(MAX_PATH, tmpDir);
                std::wstring out = std::wstring(tmpDir) + L"uvz_pipe_export.pdf";
                DeleteFileW(out.c_str());
                std::wstring err;
                bool ok = ExportPdfFromImages(out, L"测试书", L"作者甲", pages, outline, nullptr, err);
                Check(ok, "pipe pdf: export ok");
                std::vector<uint8_t> pdf;
                Check(ReadFileBytes(out, pdf) && pdf.size() > 100 &&
                          std::memcmp(pdf.data(), "%PDF", 4) == 0,
                      "pipe pdf: file has %PDF header");
                std::string text(pdf.begin(), pdf.end());
                Check(text.find("/Count 3") != std::string::npos, "pipe pdf: page count 3");
                Check(text.find("/Outlines") != std::string::npos, "pipe pdf: outline present");
                DeleteFileW(out.c_str());
            }
        }

        // ---- v1.4.0 曲面展平（实验转正）：合成弯曲页估场→展平→复测 ----
        // 夹具：字形块阵列（13×17 块、横距 24、行距 36）+ 已知正弦纵向
        // 弯曲（幅值 9 分析像素）。判定与实验门槛同口径：展平后复测的
        // 场幅值（dwMaxAmp，与弯曲度 LF-RMS 同源）至少降 40%。
        {
            auto mkTextPage = [&](int w, int h, double warpAmp) {
                PixImage im = mkImg(w, h, kWhite);
                for (int y0 = 80; y0 + 17 < h - 60; y0 += 36)
                    for (int x0 = 60; x0 + 13 < w - 60; x0 += 24)
                        fillRect(im, x0, y0, 13, 17, kBlack);
                if (warpAmp > 0) {
                    PixImage src = im;
                    const double kPi = 3.141592653589793;
                    for (int y = 0; y < im.h; ++y)
                        for (int x = 0; x < im.w; ++x) {
                            double d = warpAmp * std::sin(2.0 * kPi * x / im.w);
                            double sy = y - d;
                            int y0 = static_cast<int>(std::floor(sy));
                            double fy = sy - y0;
                            y0 = y0 < 0 ? 0 : (y0 > im.h - 2 ? im.h - 2 : y0);
                            int v = static_cast<int>(GrayOf(src.At(x, y0)) * (1 - fy) +
                                                     GrayOf(src.At(x, y0 + 1)) * fy + 0.5);
                            im.At(x, y) = MakeRGB(v, v, v);
                        }
                }
                return im;
            };
            // 弯曲页：检出场且幅值达量级；展平后复测幅值降 ≥40%。
            PixImage curved = mkTextPage(1000, 1300, 9.0);
            PageAnalysis anaC = AnalyzePage(curved);
            Check(anaC.hasDewarp, "pipe dewarp: field detected on sine-warped page");
            Check(anaC.dwMaxAmp >= 4.0f, "pipe dewarp: field amplitude in range (>=4px)");
            PipeParams pd;
            pd.dewarp = true;
            PixImage flat1 = curved;
            ApplyPipe(flat1, pd, &anaC);
            PageAnalysis anaF = AnalyzePage(flat1);
            Check(!anaF.hasDewarp || anaF.dwMaxAmp <= 0.6f * anaC.dwMaxAmp,
                  "pipe dewarp: residual amplitude drops >=40% after flattening");
            // 平页：无场或场幅 <1px（不伤原图的前提）。
            PixImage flatPage = mkTextPage(1000, 1300, 0.0);
            PageAnalysis anaP = AnalyzePage(flatPage);
            Check(!anaP.hasDewarp || anaP.dwMaxAmp < 1.0f,
                  "pipe dewarp: flat page yields no (or negligible) field");
            // 稀疏页（2 行短行）：无可靠文字行 → 自动跳过。
            PixImage sparse = mkImg(1000, 1300, kWhite);
            for (int y0 : {300, 700})
                for (int i = 0; i < 8; ++i) fillRect(sparse, 100 + i * 24, y0, 13, 17, kBlack);
            PageAnalysis anaS = AnalyzePage(sparse);
            Check(!anaS.hasDewarp, "pipe dewarp: sparse page skipped (no reliable lines)");
            // 强度 0 = 逐像素不动；强度 50 的矫正量介于 0 与 100 之间。
            PipeParams p0;
            p0.dewarp = true;
            p0.dewarpStrength = 0;
            PixImage cp0 = curved;
            ApplyPipe(cp0, p0, &anaC);
            Check(cp0.px == curved.px, "pipe dewarp: strength 0 is a no-op");
            PipeParams p50;
            p50.dewarp = true;
            p50.dewarpStrength = 50;
            PixImage cp50 = curved;
            ApplyPipe(cp50, p50, &anaC);
            PageAnalysis ana50 = AnalyzePage(cp50);
            float amp50 = ana50.hasDewarp ? ana50.dwMaxAmp : 0.0f;
            float amp100 = anaF.hasDewarp ? anaF.dwMaxAmp : 0.0f;
            Check(amp50 < anaC.dwMaxAmp && amp50 >= amp100 - 0.3f,
                  "pipe dewarp: strength 50 corrects partially (between 0 and 100)");
            // 无场分析调 DewarpImage：不动。
            PixImage tiny = mkImg(64, 64, kWhite);
            PixImage tiny0 = tiny;
            PageAnalysis anaNone;
            DewarpImage(tiny, anaNone, 100);
            Check(tiny.px == tiny0.px, "pipe dewarp: no-field analysis is a no-op");
            // 签名 v4：往返；v3 旧串兼容（展平缺省关）；预设不默认开。
            PipeParams pv;
            pv.dewarp = true;
            pv.dewarpStrength = 65;
            PipeParams pb;
            Check(PipeParams::Parse(pv.Signature(), pb) && pb == pv,
                  "pipe dewarp: v4 signature round-trip");
            Check(pv.Signature().rfind("v5", 0) == 0, "pipe dewarp: signature emits v5 (tones branch; was v4)");
            PipeParams pOld;
            Check(PipeParams::Parse("v3;il=0;is=100;ds=1;dm=0;cr=1;cm=2;dp=1;dz=4;sh=1;ua=60;"
                                    "ur=2;cl=1;cc=20;dn=0;ik=1;iks=60;bn=0;bw=25;bo=12;br=0;"
                                    "ct=0;gm=100;sp=0;so=0;fa=0",
                                    pOld) &&
                      !pOld.dewarp && pOld.ink,
                  "pipe dewarp: legacy v3 string parses, dewarp defaults off");
            Check(!PipePresetPhoto().dewarp && !PipePresetPrint().dewarp &&
                      !PipePresetText().dewarp,
                  "pipe dewarp: presets keep dewarp off");
        }
    }

    // ================= 色调级（色阶＋曲线）＋ OpenCV 口径二值化（v1.6.1 分支） =================
    {
        auto mk = [](int w, int h, uint32_t fill) {
            PixImage im;
            im.w = w;
            im.h = h;
            im.px.assign(static_cast<size_t>(w) * h, fill);
            return im;
        };
        uint8_t lut[256];
        auto lutIsIdentity = [&]() {
            for (int i = 0; i < 256; ++i)
                if (lut[i] != i) return false;
            return true;
        };

        // ---- 色阶 LUT：恒等、已知值、伽马方向、输出范围 ----
        BuildLevelsLut(LevelsParams(), lut);
        Check(lutIsIdentity(), "tones levels: default LUT is identity");
        {
            LevelsParams lv;
            lv.inBlack = 64;
            lv.inWhite = 192;
            BuildLevelsLut(lv, lut);
            Check(lut[0] == 0 && lut[64] == 0 && lut[192] == 255 && lut[255] == 255 &&
                      lut[128] == 128,
                  "tones levels: in 64..192 stretch hits known values");
            LevelsParams g;
            g.gamma100 = 200;
            BuildLevelsLut(g, lut);
            Check(lut[64] == 128, "tones levels: gamma 2.0 lifts 64 to 128");
            LevelsParams o;
            o.outBlack = 20;
            o.outWhite = 220;
            BuildLevelsLut(o, lut);
            Check(lut[0] == 20 && lut[255] == 220 && lut[128] == 120,
                  "tones levels: output range remaps endpoints and mid");
        }

        // ---- 曲线 LUT：恒等、节点精确、单调、无过冲 ----
        BuildCurveLut({}, lut);
        Check(lutIsIdentity(), "tones curve: empty points identity LUT");
        BuildCurveLut({{0, 0}, {255, 255}}, lut);
        Check(lutIsIdentity(), "tones curve: diagonal endpoints identity LUT");
        BuildCurveLut({{0, 0}, {128, 128}, {255, 255}}, lut);
        Check(lutIsIdentity(), "tones curve: collinear diagonal points identity LUT");
        std::vector<CurvePoint> scurve = {{0, 0}, {64, 32}, {192, 224}, {255, 255}};
        BuildCurveLut(scurve, lut);
        Check(lut[0] == 0 && lut[64] == 32 && lut[192] == 224 && lut[255] == 255,
              "tones curve: S-curve passes through knots exactly");
        {
            bool mono = true;
            for (int i = 0; i < 255; ++i)
                if (lut[i + 1] < lut[i]) mono = false;
            Check(mono, "tones curve: S-curve LUT monotone non-decreasing");
            bool noOver = true;
            for (size_t sgm = 0; sgm + 1 < scurve.size(); ++sgm) {
                int lo = std::min(scurve[sgm].y, scurve[sgm + 1].y);
                int hi = std::max(scurve[sgm].y, scurve[sgm + 1].y);
                for (int x = scurve[sgm].x; x <= scurve[sgm + 1].x; ++x)
                    if (lut[x] < lo || lut[x] > hi) noOver = false;
            }
            Check(noOver, "tones curve: no overshoot beyond segment endpoint range");
            // 中间调局部斜率 (224-32)/(192-64) = 1.5 > 1：对比提升、高光端点不溢出
            Check(lut[192] - lut[64] == 192 && lut[255] == 255,
                  "tones curve: S-curve midtone contrast up, highlight endpoint intact");
            std::printf("INFO tones: S-curve lut[64]=%d lut[128]=%d lut[192]=%d\n", lut[64],
                        lut[128], lut[192]);
        }
        {
            // 陡峭数据（Fritsch-Carlson 关键用例）：平-陡-平不得过冲/回环
            std::vector<CurvePoint> steep = {{0, 10}, {120, 12}, {136, 240}, {255, 245}};
            BuildCurveLut(steep, lut);
            bool ok = true;
            for (int i = 0; i < 256; ++i)
                if (lut[i] < 10 || lut[i] > 245) ok = false;
            for (int i = 0; i < 255; ++i)
                if (lut[i + 1] < lut[i]) ok = false;
            Check(ok, "tones curve: steep data stays monotone within global y range");
        }

        // ---- 通道语义：单通道只动本通道；亮度走等量增量 ----
        {
            PixImage c1 = mk(4, 1, MakeRGB(100, 150, 200));
            LevelsParams lvs[4];
            lvs[2].inBlack = 100;
            lvs[2].inWhite = 200;
            ApplyLevels(c1, lvs);
            Check(c1.px[0] == MakeRGB(100, 128, 200),
                  "tones levels: G-only edit leaves R/B untouched");
            PixImage c2 = mk(4, 1, MakeRGB(100, 150, 200));
            LevelsParams lum[4];
            lum[0].inWhite = 128;
            ApplyLevels(c2, lum);
            // GrayOf=(100*77+150*150+200*29)>>8=140 -> 拉满 255，delta=+115 等量加到 RGB
            Check(c2.px[0] == MakeRGB(215, 255, 255),
                  "tones levels: luminance edit shifts RGB by equal delta");
        }

        // ---- 恒等应用逐像素不变（随机图） ----
        {
            PixImage rnd = mk(37, 23, 0);
            uint32_t seed = 12345;
            for (auto& px : rnd.px) {
                seed = seed * 1664525u + 1013904223u;
                px = MakeRGB((seed >> 16) & 0xFF, (seed >> 8) & 0xFF, seed & 0xFF);
            }
            PixImage a = rnd, b = rnd;
            LevelsParams idl[4];
            ApplyLevels(a, idl);
            std::vector<CurvePoint> idc[4];
            ApplyCurves(b, idc);
            Check(a.px == rnd.px && b.px == rnd.px,
                  "tones: identity levels/curves application is pixel-exact no-op");
        }

        // ---- 全管线恒等不变性：基准页 + 影印预设，恒等色调不改变任何像素 ----
        {
            PixImage page = mk(400, 560, MakeRGB(238, 236, 230));
            for (int y = 0; y < 560; ++y)
                for (int x = 0; x < 400; ++x) {
                    int v = 238 - y * 18 / 560; // 纵向照度渐变
                    page.px[static_cast<size_t>(y) * 400 + x] = MakeRGB(v, v - 2, v - 8);
                }
            uint32_t seed = 999;
            for (int row = 0; row < 24; ++row) // 文本行：深色短横（伪文字笔画）
                for (int seg = 0; seg < 9; ++seg) {
                    seed = seed * 1664525u + 1013904223u;
                    int sx = 30 + static_cast<int>((seed >> 8) % 300);
                    int sy = 30 + row * 22;
                    int len = 20 + static_cast<int>((seed >> 16) % 40);
                    for (int yy = sy; yy < sy + 3 && yy < 560; ++yy)
                        for (int xx = sx; xx < sx + len && xx < 400; ++xx)
                            page.px[static_cast<size_t>(yy) * 400 + xx] = MakeRGB(52, 50, 48);
                }
            PipeParams base = PipePresetPrint();
            PixImage outA = page, outB = page;
            ApplyPipe(outA, base, nullptr);
            PipeParams withTones = base;
            withTones.curvePts[0] = {{0, 0}, {255, 255}}; // 显式恒等曲线
            ApplyPipe(outB, withTones, nullptr);
            Check(outA.px == outB.px && outA.w == outB.w && outA.h == outB.h,
                  "tones: full pipeline output identical with identity tone stages");
            Check(withTones.Signature() == base.Signature(),
                  "tones: identity tone params omitted from signature (canonical)");
            std::string v5 = base.Signature();
            std::string v4 = "v4" + v5.substr(2);
            PipeParams fromV4;
            Check(PipeParams::Parse(v4, fromV4) && fromV4 == base && !fromV4.LevelsActive() &&
                      !fromV4.CurvesActive() && fromV4.binMethod == 0,
                  "tones: legacy v4 string parses to identity tones + legacy binarize method");
        }

        // ---- 持久化往返：非恒等色调 + OpenCV 法参数 ----
        {
            PipeParams q;
            q.levels[0].inBlack = 30;
            q.levels[0].gamma100 = 120;
            q.levels[3].outWhite = 200;
            q.curvePts[0] = {{0, 10}, {128, 140}, {255, 250}};
            q.curvePts[2] = {{0, 0}, {255, 200}};
            q.binarize = true;
            q.binMethod = 2;
            q.binBlock = 31;
            q.binC = -5;
            std::string sig = q.Signature();
            PipeParams r;
            Check(PipeParams::Parse(sig, r) && r == q,
                  "tones: v5 signature round-trips levels/curves/binMethod");
            Check(sig.find(";lv0=") != std::string::npos && sig.find(";cu0=") != std::string::npos &&
                      sig.find(";bm=2") != std::string::npos,
                  "tones: v5 signature carries lv/cu/bm keys");
        }

        // ---- 非默认效果实测 1：色阶压暗部（暗部统计按预期下移） ----
        {
            PixImage img = mk(90, 10, MakeRGB(40, 40, 40));       // 暗部区 40
            for (int y = 0; y < 10; ++y)
                for (int x = 30; x < 60; ++x)
                    img.px[static_cast<size_t>(y) * 90 + x] = MakeRGB(128, 128, 128); // 中间调
            for (int y = 0; y < 10; ++y)
                for (int x = 60; x < 90; ++x)
                    img.px[static_cast<size_t>(y) * 90 + x] = MakeRGB(240, 240, 240); // 纸面
            LevelsParams lvs[4];
            lvs[0].inBlack = 32;
            ApplyLevels(img, lvs);
            auto meanAt = [&](int x0) {
                long s = 0;
                for (int y = 0; y < 10; ++y)
                    for (int x = x0; x < x0 + 30; ++x)
                        s += GrayOf(img.px[static_cast<size_t>(y) * 90 + x]);
                return s / 300;
            };
            long sh = meanAt(0), mid = meanAt(30), pap = meanAt(60);
            std::printf("INFO tones: levels inBlack=32 shadow 40->%ld mid 128->%ld paper 240->%ld\n",
                        sh, mid, pap);
            Check(sh == 9 && mid == 110 && pap == 238,
                  "tones effect: levels crush shadows as predicted (40->9, 128->110, 240->238)");
        }

        // ---- OpenCV 口径二值化：公式核对（均匀场/阶跃边缘） ----
        {
            PixImage uni = mk(40, 30, MakeRGB(100, 100, 100));
            PixImage m1 = uni, m2 = uni, m3 = uni;
            BinarizeCvMean(m1, 25, 10);
            BinarizeCvMean(m2, 25, 0);
            BinarizeCvGauss(m3, 25, 10);
            bool allW = true, allB = true;
            for (uint32_t px : m1.px) if (px != MakeRGB(255, 255, 255)) allW = false;
            for (uint32_t px : m3.px) if (px != MakeRGB(255, 255, 255)) allW = false;
            for (uint32_t px : m2.px) if (px != MakeRGB(0, 0, 0)) allB = false;
            Check(allW, "cvbin: uniform field C>0 -> all white (mean & gauss)");
            Check(allB, "cvbin: uniform field C=0 -> all black (strict > rule)");
            PixImage step = mk(60, 40, MakeRGB(50, 50, 50));
            for (int y = 0; y < 40; ++y)
                for (int x = 30; x < 60; ++x)
                    step.px[static_cast<size_t>(y) * 60 + x] = MakeRGB(200, 200, 200);
            PixImage sm = step, sg = step;
            BinarizeCvMean(sm, 11, 5);
            BinarizeCvGauss(sg, 11, 5);
            auto at = [](const PixImage& im, int x, int y) {
                return im.px[static_cast<size_t>(y) * im.w + x];
            };
            Check(at(sm, 5, 20) == MakeRGB(255, 255, 255) && at(sm, 29, 20) == MakeRGB(0, 0, 0) &&
                      at(sm, 30, 20) == MakeRGB(255, 255, 255),
                  "cvbin mean: step edge far=dark-side white, edge dark black, bright white");
            Check(at(sg, 5, 20) == MakeRGB(255, 255, 255) && at(sg, 29, 20) == MakeRGB(0, 0, 0) &&
                      at(sg, 30, 20) == MakeRGB(255, 255, 255),
                  "cvbin gauss: step edge far=dark-side white, edge dark black, bright white");
        }

        // ---- 方法分发：ApplyPipe 的 binarize 分支按 binMethod 走对应实现 ----
        {
            PixImage src = mk(60, 40, MakeRGB(230, 230, 230));
            for (int y = 8; y < 32; ++y)
                for (int x = 10; x < 50; ++x)
                    src.px[static_cast<size_t>(y) * 60 + x] = MakeRGB(60, 60, 60);
            PipeParams p0;
            p0.binarize = true;
            PixImage a = src, expect = src;
            ApplyPipe(a, p0, nullptr);
            BinarizeAdaptive(expect, p0.binWindow, p0.binOffset);
            DeburrBinary(expect); // 管线二值化分支在阈值化后固定去毛刺
            Check(a.px == expect.px, "cvbin dispatch: method 0 == legacy BinarizeAdaptive (+deburr)");
            PipeParams p1 = p0;
            p1.binMethod = 1;
            p1.binBlock = 15;
            p1.binC = 8;
            PixImage b = src;
            expect = src;
            ApplyPipe(b, p1, nullptr);
            BinarizeCvMean(expect, 15, 8);
            DeburrBinary(expect);
            Check(b.px == expect.px, "cvbin dispatch: method 1 == BinarizeCvMean (+deburr)");
            PipeParams dflt;
            Check(dflt.binMethod == 0 && dflt.Signature().find("bm=") == std::string::npos,
                  "cvbin dispatch: default method 0 emits no bm key (legacy renders unchanged)");
        }
    }

    // ================= 一期收尾：打印/另存/目录编辑/BookInfo 表单/加密包/新来源/全屏周边/专项核验 =================
    {
        auto put16 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(static_cast<uint8_t>(x & 0xFF));
            v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
        };
        auto put32 = [&](std::vector<uint8_t>& v, uint32_t x) {
            put16(v, x & 0xFFFF);
            put16(v, (x >> 16) & 0xFFFF);
        };
        auto put64 = [&](std::vector<uint8_t>& v, uint64_t x) {
            put32(v, static_cast<uint32_t>(x & 0xFFFFFFFFu));
            put32(v, static_cast<uint32_t>(x >> 32));
        };
        auto pngDims = [](const std::vector<uint8_t>& png, int& w, int& h) {
            if (png.size() < 24 || std::memcmp(png.data(), "\x89PNG", 4) != 0) return false;
            w = (png[16] << 24) | (png[17] << 16) | (png[18] << 8) | png[19];
            h = (png[20] << 24) | (png[21] << 16) | (png[22] << 8) | png[23];
            return true;
        };
        wchar_t tmpDir[MAX_PATH];
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring tdir = std::wstring(tmpDir) + L"uvztest_p1\\";
        CreateDirectoryW(tdir.c_str(), nullptr);
        const std::vector<uint8_t> jpgDummy = {0xFF, 0xD8, 0xFF, 0xE0, 1, 2, 3, 0xFF, 0xD9};

        // ---------- cov002 放最后（文件夹源 + ZIP 源） ----------
        {
            std::wstring dir = tdir + L"covbook\\";
            CreateDirectoryW(dir.c_str(), nullptr);
            for (const wchar_t* n : {L"cov001.pdg", L"cov002.pdg", L"000001.pdg",
                                     L"000002.pdg", L"bac001.pdg"})
                WriteFileBytes(dir + n, jpgDummy.data(), jpgDummy.size());
            std::wstring err;
            auto b = OpenBook(dir, err);
            Check(b != nullptr && b->pages.size() == 5, "cov002: folder book 5 pages");
            if (b && b->pages.size() == 5) {
                Check(b->pages[0].name == L"cov001.pdg" && b->pages[4].name == L"cov002.pdg" &&
                          b->pages[3].name == L"bac001.pdg",
                      "cov002: moved to very last (folder)");
            }
            // ZIP 源同规则
            std::vector<MemberItem> items;
            for (const char* n : {"cov001.jpg", "cov002.jpg", "000001.jpg", "bac001.jpg"}) {
                MemberItem it;
                it.name = it.originalName = ToWide(n);
                it.bytes = jpgDummy;
                items.push_back(std::move(it));
            }
            PackageTransform t;
            std::wstring zpath = tdir + L"covbook.uvz";
            Check(WritePackageFile(items, t, zpath, err), "cov002: zip pkg written");
            auto zb = OpenBook(zpath, err);
            Check(zb != nullptr && zb->pages.size() == 4 &&
                      zb->pages[3].name == L"cov002.jpg" && zb->pages[2].name == L"bac001.jpg",
                  "cov002: moved to very last (zip)");
            DeleteFileW(zpath.c_str());
            for (const wchar_t* n : {L"cov001.pdg", L"cov002.pdg", L"000001.pdg",
                                     L"000002.pdg", L"bac001.pdg"})
                DeleteFileW((dir + n).c_str());
            RemoveDirectoryW(dir.c_str());
        }

        // ---------- 打印页集计算 ----------
        {
            auto eq = [](const std::vector<int>& a, std::initializer_list<int> b) {
                return a == std::vector<int>(b);
            };
            Check(eq(ComputePrintPages(10, PrintRangeMode::All, 0, 1, 10, PrintParity::Both),
                     {0, 1, 2, 3, 4, 5, 6, 7, 8, 9}),
                  "print: all");
            Check(eq(ComputePrintPages(10, PrintRangeMode::Current, 4, 1, 10, PrintParity::Both),
                     {4}),
                  "print: current");
            Check(eq(ComputePrintPages(10, PrintRangeMode::Range, 0, 3, 6, PrintParity::Both),
                     {2, 3, 4, 5}),
                  "print: range 3-6");
            Check(eq(ComputePrintPages(10, PrintRangeMode::Range, 0, 0, 99, PrintParity::Both),
                     {0, 1, 2, 3, 4, 5, 6, 7, 8, 9}),
                  "print: range clamped");
            Check(eq(ComputePrintPages(10, PrintRangeMode::All, 0, 1, 10, PrintParity::Odd),
                     {0, 2, 4, 6, 8}),
                  "print: odd pages");
            Check(eq(ComputePrintPages(10, PrintRangeMode::All, 0, 1, 10, PrintParity::Even),
                     {1, 3, 5, 7, 9}),
                  "print: even pages");
            Check(eq(ComputePrintPages(10, PrintRangeMode::Range, 0, 2, 5, PrintParity::Odd),
                     {2, 4}),
                  "print: range+odd");
            Check(ComputePrintPages(10, PrintRangeMode::Range, 0, 20, 30, PrintParity::Both)
                      .empty(),
                  "print: out-of-range empty");
            PrintRect s0 = PrintSlotRect(1000, 1400, 40, true, 0, 20);
            PrintRect s1 = PrintSlotRect(1000, 1400, 40, true, 1, 20);
            Check(s0.x >= 40 && s1.y > s0.y && s1.y + s1.h <= 1400 - 40,
                  "print: 2-up slots inside paper, stacked on long edge");
            PrintRect fit = PrintFitRect(500, 1000, PrintRect{0, 0, 400, 400});
            Check(fit.w == 200 && fit.h == 400 && fit.x == 100 && fit.y == 0,
                  "print: fit rect keeps aspect, centered");
        }

        // ---------- 目录编辑操作 + 写回重开一致 ----------
        {
            std::vector<TocEntry> e = {
                {L"甲", 1, 1, 5}, {L"乙", 2, 2, 5}, {L"丙", 2, 3, 5}, {L"丁", 1, 4, 5}};
            Check(TocSubtreeEnd(e, 0) == 3, "toc edit: subtree end of 甲 == 3");
            auto titles = [](const std::vector<TocEntry>& v) {
                std::wstring s;
                for (auto& x : v) s += x.title;
                return s;
            };
            std::vector<TocEntry> m = e;
            Check(TocMoveUp(m, 2) && titles(m) == L"甲丙乙丁", "toc edit: move up swaps siblings");
            m = e;
            Check(TocMoveDown(m, 0) && titles(m) == L"丁甲乙丙", "toc edit: move down swaps subtrees");
            m = e;
            Check(TocPromote(m, 1) && m[1].depth == 1 && titles(m) == L"甲乙丙丁",
                  "toc edit: promote");
            m = e;
            Check(!TocDemote(m, 0), "toc edit: demote first entry rejected");
            Check(TocDemote(m, 3) && m[3].depth == 2, "toc edit: demote last under prev");
            m = e;
            TocDeleteSubtree(m, 0);
            Check(m.size() == 1 && m[0].title == L"丁", "toc edit: delete subtree");

            // ZIP 包写回：改目录 → ReplaceMemberInPackageEx → .bak 在、重开一致
            BookInfoData info;
            info.kv.push_back({L"书名", L"目录编辑测试书"});
            std::vector<MemberItem> items;
            auto addItem = [&](const wchar_t* n, std::vector<uint8_t> b) {
                MemberItem it;
                it.name = it.originalName = n;
                it.bytes = std::move(b);
                items.push_back(std::move(it));
            };
            addItem(L"BookInfo.dat", WriteBookInfo(info));
            addItem(L"BookContents.dat",
                    WriteBookContents(std::vector<TocEntry>{{L"旧章", 1, 1, 5}}));
            addItem(L"000001.pdg", jpgDummy);
            PackageTransform t;
            std::wstring zpath = tdir + L"tocedit.uvz";
            std::wstring err;
            Check(WritePackageFile(items, t, zpath, err), "toc edit: pkg written");
            std::vector<TocEntry> edited = {{L"新第一章", 1, 1, 5}, {L"新节", 2, 1, 5}};
            Check(ReplaceMemberInPackageEx(zpath, L"BookContents.dat",
                                           WriteBookContents(edited), err, ""),
                  "toc edit: replace member ok");
            Check(GetFileAttributesW((zpath + L".bak").c_str()) != INVALID_FILE_ATTRIBUTES,
                  "toc edit: .bak exists");
            auto rb = OpenBook(zpath, err);
            Check(rb != nullptr && rb->toc.size() == 2 && rb->toc[0].title == L"新第一章" &&
                      rb->toc[1].title == L"新节",
                  "toc edit: reopened toc == edited");
            auto bb = OpenBook(zpath + L".bak", err);
            Check(bb != nullptr && bb->toc.size() == 1 && bb->toc[0].title == L"旧章",
                  "toc edit: .bak keeps original toc");
            DeleteFileW(zpath.c_str());
            DeleteFileW((zpath + L".bak").c_str());
        }

        // ---------- v1.6.5：网络书签写回不备份（包源/文件夹源）；OCR 口径仍备份 ----------
        {
            std::vector<TocEntry> fetched = {{L"网络第一章", 1, 1, 5}, {L"网络第二章", 1, 9, 5}};
            // 包源：ReplaceMemberInPackageEx(makeBackup=false) → 无 .uvz.bak、成员已替换
            BookInfoData ninfo;
            ninfo.kv.push_back({L"书名", L"网络书签测试书"});
            std::vector<MemberItem> nitems;
            auto nAdd = [&](const wchar_t* n, std::vector<uint8_t> b) {
                MemberItem it;
                it.name = it.originalName = n;
                it.bytes = std::move(b);
                nitems.push_back(std::move(it));
            };
            nAdd(L"BookInfo.dat", WriteBookInfo(ninfo));
            nAdd(L"BookContents.dat",
                 WriteBookContents(std::vector<TocEntry>{{L"旧目录", 1, 1, 5}}));
            nAdd(L"000001.pdg", jpgDummy);
            PackageTransform nt;
            std::wstring nzpath = tdir + L"nettoc-nobak.uvz";
            std::wstring nerr;
            Check(WritePackageFile(nitems, nt, nzpath, nerr), "nettoc nobak: pkg written");
            Check(ReplaceMemberInPackageEx(nzpath, L"BookContents.dat",
                                           WriteBookContents(fetched), nerr, "",
                                           /*makeBackup=*/false),
                  "nettoc nobak: replace member ok");
            Check(GetFileAttributesW((nzpath + L".bak").c_str()) == INVALID_FILE_ATTRIBUTES,
                  "nettoc nobak: no .uvz.bak left");
            auto nrb = OpenBook(nzpath, nerr);
            Check(nrb != nullptr && nrb->toc.size() == 2 &&
                      nrb->toc[0].title == L"网络第一章" && nrb->toc[1].page == 9,
                  "nettoc nobak: reopened toc == fetched");
            DeleteFileW(nzpath.c_str());

            // 文件夹源：WriteFileWithOptionalBak(false) → 无 .dat.bak、内容已替换
            std::wstring fdir = tdir + L"nettocdir";
            CreateDirectoryW(fdir.c_str(), nullptr);
            std::wstring datPath = fdir + L"\\BookContents.dat";
            Check(WriteWholeFile(datPath,
                                 WriteBookContents(std::vector<TocEntry>{{L"旧目录", 1, 1, 5}})),
                  "nettoc nobak dir: seed dat written");
            Check(WriteFileWithOptionalBak(datPath, WriteBookContents(fetched), false),
                  "nettoc nobak dir: write ok");
            Check(GetFileAttributesW((datPath + L".bak").c_str()) == INVALID_FILE_ATTRIBUTES,
                  "nettoc nobak dir: no .dat.bak left");
            std::vector<uint8_t> raw;
            Check(ReadWholeFileBytes(datPath, raw), "nettoc nobak dir: read back");
            BookContentsResult parsed = ParseBookContents(raw.data(), raw.size());
            Check(parsed.ok && parsed.entries.size() == 2 &&
                      parsed.entries[0].title == L"网络第一章",
                  "nettoc nobak dir: dat == fetched");

            // OCR 口径锁定：同函数 makeBackup=true → .dat.bak 在且存上一版目录
            Check(WriteFileWithOptionalBak(datPath,
                                           WriteBookContents(std::vector<TocEntry>{
                                               {L"OCR新目录", 1, 1, 5}}),
                                           true),
                  "ocr bak dir: write ok");
            Check(GetFileAttributesW((datPath + L".bak").c_str()) != INVALID_FILE_ATTRIBUTES,
                  "ocr bak dir: .dat.bak exists");
            std::vector<uint8_t> bakRaw;
            Check(ReadWholeFileBytes(datPath + L".bak", bakRaw), "ocr bak dir: read bak");
            BookContentsResult bakParsed = ParseBookContents(bakRaw.data(), bakRaw.size());
            Check(bakParsed.ok && bakParsed.entries.size() == 2 &&
                      bakParsed.entries[0].title == L"网络第一章",
                  "ocr bak dir: .bak keeps previous toc");
            DeleteFileW(datPath.c_str());
            DeleteFileW((datPath + L".bak").c_str());
            RemoveDirectoryW(fdir.c_str());
        }

        // ---------- BookInfo 表单：InfoSetKey 合并语义 ----------
        {
            BookInfoData d;
            d.kv.push_back({L"未知键X", L"1"});
            d.kv.push_back({L"书名", L"旧名"});
            InfoSetKey(d, L"书名", L"新名");
            Check(d.kv.size() == 2 && d.kv[0].first == L"未知键X" && d.Get(L"书名") == L"新名",
                  "info form: set existing in place, unknown kept");
            InfoSetKey(d, L"作者", L"某作者");
            Check(d.kv.size() == 3 && d.kv[2].first == L"作者" && d.kv[0].first == L"未知键X",
                  "info form: new known key appended by rank, unknown untouched");
            Check(KnownInfoKeys().size() == 16, "info form: 16 known keys");
        }

        // ---------- ZipCrypto 加密包：对/错/无密码 ----------
        {
            // 互操作向量：测试内独立的标准 ZipCrypto 实现（原始 CRC 表更新，
            // 与 APPNOTE/Info-ZIP/Python zipfile 同口径）与产品实现双向对验，
            // 防止密钥调度口径退化（自加密自解密的往返测不出这种偏差）。
            {
                uint32_t tab[256];
                for (uint32_t n = 0; n < 256; ++n) {
                    uint32_t c = n;
                    for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
                    tab[n] = c;
                }
                struct StdKeys {
                    uint32_t k0 = 0x12345678u, k1 = 0x23456789u, k2 = 0x34567890u;
                    const uint32_t* tab;
                    void Upd(uint8_t c) {
                        k0 = tab[(k0 ^ c) & 0xFF] ^ (k0 >> 8);
                        k1 = (k1 + (k0 & 0xFF)) * 134775813u + 1u;
                        k2 = tab[(k2 ^ (k1 >> 24)) & 0xFF] ^ (k2 >> 8);
                    }
                    uint8_t Magic() const {
                        uint32_t t = (k2 & 0xFFFFu) | 2u;
                        return static_cast<uint8_t>((t * (t ^ 1u)) >> 8);
                    }
                    void Init(const std::string& pw) {
                        for (char ch : pw) Upd(static_cast<uint8_t>(ch));
                    }
                };
                const std::vector<uint8_t> plain = {'H', 'e', 'l', 'l', 'o', ' ', 'Z', 'i', 'p'};
                // 标准实现加密 → 产品实现解密
                std::vector<uint8_t> cipher(12, 0x42);
                cipher.insert(cipher.end(), plain.begin(), plain.end());
                {
                    StdKeys sk;
                    sk.tab = tab;
                    sk.Init("secret");
                    for (auto& b : cipher) {
                        uint8_t p = b;
                        b = static_cast<uint8_t>(p ^ sk.Magic());
                        sk.Upd(p);
                    }
                }
                std::vector<uint8_t> dec;
                Check(ZipCryptoDecryptPayload(cipher.data(), cipher.size(), "secret", dec) &&
                          dec == plain,
                      "crypto interop: standard encrypt -> product decrypt");
                // 产品实现加密 → 标准实现解密
                std::vector<uint8_t> prod;
                ZipCryptoEncryptPayload(plain.data(), plain.size(), "secret", 0xAB, 0x42, prod);
                {
                    StdKeys sk;
                    sk.tab = tab;
                    sk.Init("secret");
                    std::vector<uint8_t> back = prod;
                    for (auto& b : back) {
                        uint8_t p = static_cast<uint8_t>(b ^ sk.Magic());
                        sk.Upd(p);
                        b = p;
                    }
                    Check(back.size() == prod.size() &&
                              std::equal(back.begin() + 12, back.end(), plain.begin()),
                          "crypto interop: product encrypt -> standard decrypt");
                }
            }
            BookInfoData info;
            info.kv.push_back({L"书名", L"加密测试书"});
            struct Ent {
                std::string name;
                std::vector<uint8_t> data;
            };
            std::vector<Ent> ents = {{"BookInfo.dat", WriteBookInfo(info)},
                                     {"000001.pdg", jpgDummy},
                                     {"000002.pdg", jpgDummy}};
            const std::string pw = "secret";
            std::vector<uint8_t> z;
            std::vector<uint32_t> offs, crcs;
            std::vector<uint32_t> encSizes;
            for (auto& e : ents) {
                offs.push_back(static_cast<uint32_t>(z.size()));
                uint32_t crc = mz_crc32(MZ_CRC32_INIT, e.data.data(), e.data.size());
                crcs.push_back(crc);
                std::vector<uint8_t> enc;
                ZipCryptoEncryptPayload(e.data.data(), e.data.size(), pw,
                                        static_cast<uint8_t>((crc >> 24) & 0xFF), 0x42, enc);
                encSizes.push_back(static_cast<uint32_t>(enc.size()));
                put32(z, 0x04034b50);
                put16(z, 20); put16(z, 1); put16(z, 0); put16(z, 0); put16(z, 0x21);
                put32(z, crc);
                put32(z, static_cast<uint32_t>(enc.size()));
                put32(z, static_cast<uint32_t>(e.data.size()));
                put16(z, static_cast<uint32_t>(e.name.size())); put16(z, 0);
                z.insert(z.end(), e.name.begin(), e.name.end());
                z.insert(z.end(), enc.begin(), enc.end());
            }
            uint32_t cdOff = static_cast<uint32_t>(z.size());
            for (size_t i = 0; i < ents.size(); ++i) {
                put32(z, 0x02014b50);
                put16(z, 20); put16(z, 20); put16(z, 1); put16(z, 0); put16(z, 0);
                put16(z, 0x21);
                put32(z, crcs[i]);
                put32(z, encSizes[i]);
                put32(z, static_cast<uint32_t>(ents[i].data.size()));
                put16(z, static_cast<uint32_t>(ents[i].name.size()));
                put16(z, 0); put16(z, 0); put16(z, 0); put16(z, 0);
                put32(z, 0); put32(z, offs[i]);
                z.insert(z.end(), ents[i].name.begin(), ents[i].name.end());
            }
            uint32_t cdSize = static_cast<uint32_t>(z.size()) - cdOff;
            put32(z, 0x06054b50);
            put16(z, 0); put16(z, 0);
            put16(z, static_cast<uint32_t>(ents.size()));
            put16(z, static_cast<uint32_t>(ents.size()));
            put32(z, cdSize); put32(z, cdOff); put16(z, 0);
            std::wstring zpath = tdir + L"encrypted.uvz";
            Check(WriteFileBytes(zpath, z.data(), z.size()), "crypto: fixture written");

            std::wstring err;
            auto noOpt = OpenBook(zpath, err);
            Check(noOpt == nullptr && err.find(L"加密") != std::wstring::npos,
                  "crypto: no password -> explicit error");
            OpenBookOptions wopt;
            wopt.passwords = {"wrong1", "wrong2"};
            auto wb = OpenBook(zpath, err, &wopt);
            Check(wb == nullptr && wopt.passwordRequired && wopt.passwordFailed,
                  "crypto: wrong passwords flagged (required+failed)");
            OpenBookOptions ropt;
            ropt.passwords = {"wrong1", "secret"};
            auto rb2 = OpenBook(zpath, err, &ropt);
            Check(rb2 != nullptr && ropt.usedPassword == "secret",
                  "crypto: right password opens, usedPassword reported");
            if (rb2) {
                Check(rb2->title == L"加密测试书" && rb2->pages.size() == 2,
                      "crypto: title/pages from encrypted members");
                std::vector<uint8_t> page;
                Check(rb2->ReadPage(0, page) && page == jpgDummy,
                      "crypto: page bytes decrypted exactly");
            }
            HealthReport hr = RunHealthCheck(zpath, "secret");
            Check(hr.sourceOk, "crypto: health ok with right password");
            HealthReport hw = RunHealthCheck(zpath, "nope");
            Check(!hw.sourceOk, "crypto: health fails loudly with wrong password");
            DeleteFileW(zpath.c_str());
        }

        // ---------- 密码表 + 新设置项 INI 往返 ----------
        {
            std::wstring ini = tdir + L"p1_settings.ini";
            DeleteFileW(ini.c_str());
            std::vector<std::wstring> pws = {L"abc", L"密码甲-1"};
            SavePasswords(ini, pws);
            Check(LoadPasswords(ini) == pws, "passwords: INI roundtrip (incl. CJK)");
            Check(!AddPassword(pws, L"abc") && pws.size() == 2, "passwords: duplicate rejected");
            Check(AddPassword(pws, L"new") && pws.size() == 3, "passwords: add new");
            ReaderSettings s;
            s.tocShowPage = false;
            s.hiddenTbCmds = L"101,301";
            SaveSettings(ini, s);
            ReaderSettings r = LoadSettings(ini);
            Check(!r.tocShowPage && r.hiddenTbCmds == L"101,301",
                  "settings: tocShowPage/hiddenTbCmds roundtrip");
            Check(!ReaderSettings{}.tocShowPage, "settings: tocShowPage defaults false (v1.6.6)");
            // v1.6.6 一次性迁移：无 TocPageV166 标记时旧存 TocShowPage=1 视为关；
            // SaveSettings 写标记后，用户重新勾开的值应被采信并持久化。
            std::wstring ini2 = tdir + L"p1_settings_mig.ini";
            DeleteFileW(ini2.c_str());
            WritePrivateProfileStringW(L"View", L"TocShowPage", L"1", ini2.c_str());
            Check(!LoadSettings(ini2).tocShowPage,
                  "settings: v1.6.6 migration ignores legacy TocShowPage=1 without marker");
            ReaderSettings s2;
            s2.tocShowPage = true;
            SaveSettings(ini2, s2);
            Check(LoadSettings(ini2).tocShowPage,
                  "settings: tocShowPage=1 honored after migration marker written");
            DeleteFileW(ini2.c_str());
            DeleteFileW(ini.c_str());
        }

        // ---------- TIFF 多帧来源 ----------
        {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            IWICImagingFactory* fac = nullptr;
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(&fac));
            Check(fac != nullptr, "tiff: WIC factory");
            std::wstring tpath = tdir + L"frames.tif";
            if (fac) {
                IStream* stream = nullptr;
                SHCreateStreamOnFileEx(tpath.c_str(), STGM_CREATE | STGM_WRITE,
                                       FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &stream);
                IWICBitmapEncoder* enc = nullptr;
                fac->CreateEncoder(GUID_ContainerFormatTiff, nullptr, &enc);
                bool built = stream && enc && SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache));
                const int dims[3][2] = {{64, 48}, {80, 60}, {50, 50}};
                for (int f = 0; built && f < 3; ++f) {
                    int w = dims[f][0], h = dims[f][1];
                    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4, 0x7F);
                    IWICBitmap* bmp = nullptr;
                    built = SUCCEEDED(fac->CreateBitmapFromMemory(
                        w, h, GUID_WICPixelFormat32bppBGRA, w * 4,
                        static_cast<UINT>(px.size()), px.data(), &bmp));
                    IWICBitmapFrameEncode* fe = nullptr;
                    IPropertyBag2* props = nullptr;
                    if (built && SUCCEEDED(enc->CreateNewFrame(&fe, &props)) && fe) {
                        built = SUCCEEDED(fe->Initialize(props)) &&
                                SUCCEEDED(fe->WriteSource(bmp, nullptr)) &&
                                SUCCEEDED(fe->Commit());
                        fe->Release();
                    }
                    if (props) props->Release();
                    if (bmp) bmp->Release();
                }
                if (built) built = SUCCEEDED(enc->Commit());
                Check(built, "tiff: 3-frame fixture written");
                if (enc) enc->Release();
                if (stream) stream->Release();
                std::wstring err;
                auto tb = OpenBook(tpath, err);
                Check(tb != nullptr && tb->pages.size() == 3, "tiff: 3 frames == 3 pages");
                if (tb && tb->pages.size() == 3) {
                    std::vector<uint8_t> png;
                    int w = 0, h = 0;
                    Check(tb->ReadPage(1, png) && pngDims(png, w, h) && w == 80 && h == 60,
                          "tiff: frame 2 renders at 80x60");
                }
                fac->Release();
            }
            CoUninitialize();
            DeleteFileW(tpath.c_str());
        }

        // ---------- PDF 页数（结构解析 + 渲染钩子） ----------
        {
            const char* mini = "%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n"
                               "2 0 obj<</Type/Pages/Count 7/Kids[]>>endobj\n";
            double mw = 0, mh = 0;
            Check(PdfCountPages(reinterpret_cast<const uint8_t*>(mini), std::strlen(mini),
                                &mw, &mh) == 7,
                  "pdf: /Count parsed from Pages dict");
            // 用既有导出器造一个真 3 页 PDF
            std::wstring ppath = tdir + L"three.pdf";
            {
                // 手写最小 3 页 PDF（/Type /Pages 的 /Count 3 + 三个 /Type /Page）。
                const char* pdf3 =
                    "%PDF-1.4\n"
                    "1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n"
                    "2 0 obj<</Type/Pages/Count 3/Kids[3 0 R 4 0 R 5 0 R]>>endobj\n"
                    "3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]>>endobj\n"
                    "4 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]>>endobj\n"
                    "5 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]>>endobj\n";
                WriteFileBytes(ppath, reinterpret_cast<const uint8_t*>(pdf3), std::strlen(pdf3));
            }
            std::wstring err;
            auto pb = OpenBook(ppath, err);
            Check(pb != nullptr && pb->pages.size() == 3, "pdf: opens with 3 pages");
            if (pb) {
                std::vector<uint8_t> out;
                Check(!pb->ReadPage(0, out), "pdf: no renderer -> page read fails gracefully");
                RegisterPdfRenderer([](const std::wstring&, int, double, double, int,
                                       std::vector<uint8_t>& o) {
                    o = {0x89, 'P', 'N', 'G', 1, 2, 3};
                    return true;
                });
                Check(pb->ReadPage(0, out) && out.size() == 7,
                      "pdf: registered renderer is used");
                RegisterPdfRenderer(nullptr);
            }
            DeleteFileW(ppath.c_str());
        }

        // ---------- DjVu 来源 ----------
        {
            std::wstring err;
            auto db = OpenDjvuBook(L"sample.djvu", err);
            Check(db == nullptr && !err.empty(),
                  "djvu: unsupported format reported");
        }

        // ---------- PDF 探尺寸免渲染 + 真文件解析（P0 卡死样本） ----------
        {
            // 612x792 的书探尺寸应报 1275x1650（150 DPI），且在无任何渲染
            // 钩子时也成立——证明 ProbePageSize 不走 ReadPage，这是大 PDF
            // 打开时布局逐页探尺寸不再触发整页渲染的结构前提。
            const char* pdf3 =
                "%PDF-1.4\n"
                "1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n"
                "2 0 obj<</Type/Pages/Count 3/Kids[3 0 R 4 0 R 5 0 R]>>endobj\n"
                "3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]>>endobj\n"
                "4 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]>>endobj\n"
                "5 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]>>endobj\n";
            std::wstring ppath = tdir + L"probe.pdf";
            WriteFileBytes(ppath, reinterpret_cast<const uint8_t*>(pdf3), std::strlen(pdf3));
            std::wstring err;
            auto pb = OpenBook(ppath, err);
            Check(pb != nullptr && pb->pages.size() == 3, "pdfprobe: opens with 3 pages");
            if (pb) {
                int w = 0, h = 0;
                Check(pb->ProbePageSize(0, w, h) && w == 1275 && h == 1650,
                      "pdfprobe: size 1275x1650 from MediaBox, no render");
                Check(!pb->AsyncRenderBacked(), "pdfprobe: no async host registered in tests");
            }
            DeleteFileW(ppath.c_str());

            // 真文件大样本（本地留存，未随仓库附带）：数百页量级的真实
            // PDF。解析器面对经典 xref/未加密结构应快速给出页数与
            // MediaBox，以此把「解析器慢路径/死循环」从嫌疑名单里排除。
            std::vector<uint8_t> real;
            if (ReadFileBytes(samplesDir + L"realbook_sample.pdf", real)) {
                double mw = 0, mh = 0;
                LARGE_INTEGER q0{}, q1{}, qf{};
                QueryPerformanceFrequency(&qf);
                QueryPerformanceCounter(&q0);
                int n = PdfCountPages(real.data(), real.size(), &mw, &mh);
                QueryPerformanceCounter(&q1);
                double ms = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 /
                            static_cast<double>(qf.QuadPart);
                std::printf("INFO pdfreal: %zu bytes, count=%d, mediabox=%.1fx%.1f, "
                            "parse=%.1f ms\n",
                            real.size(), n, mw, mh, ms);
                Check(n > 0, "pdfreal: page count > 0");
                Check(mw > 0 && mh > 0, "pdfreal: MediaBox positive");
                Check(ms < 10000.0, "pdfreal: parse well under 10 s");
                std::wstring err2;
                auto rb = OpenPdfBook(samplesDir + L"realbook_sample.pdf",
                                      err2);
                Check(rb != nullptr && rb->pages.size() == static_cast<size_t>(n),
                      "pdfreal: opens with counted pages");
                if (rb) {
                    int w = 0, h = 0;
                    // 期望尺寸由 MediaBox 按 150 DPI 换算（宽截断、高等比）。
                    int ew = static_cast<int>(mw * 150.0 / 72.0);
                    int eh = static_cast<int>(mh * ew / mw);
                    Check(rb->ProbePageSize(0, w, h) && w == ew && h == eh,
                          "pdfreal: probe size matches MediaBox without rendering");
                    Check(rb->ProbePageSize(n - 1, w, h) && w == ew && h == eh,
                          "pdfreal: probe last page size");
                }
            } else {
                std::printf("INFO pdfreal: sample not present, skipped\n");
            }
        }

        // ---------- ZIP64：(a) 条目带 ZIP64 扩展字段 (b) 中央目录越过 2GB ----------
        {
            // (b) 小包 + ZIP64 extra（头内尺寸填 0xFFFFFFFF，真实尺寸在 extra 里）
            std::vector<uint8_t> z;
            std::string nm = "000001.pdg";
            uint32_t crc = mz_crc32(MZ_CRC32_INIT, jpgDummy.data(), jpgDummy.size());
            auto extra64 = [&](uint64_t uncomp, uint64_t comp) {
                std::vector<uint8_t> ex;
                put16(ex, 0x0001);
                put16(ex, 16);
                put64(ex, uncomp);
                put64(ex, comp);
                return ex;
            };
            std::vector<uint8_t> ex = extra64(jpgDummy.size(), jpgDummy.size());
            put32(z, 0x04034b50);
            put16(z, 45); put16(z, 0); put16(z, 0); put16(z, 0); put16(z, 0x21);
            put32(z, crc); put32(z, 0xFFFFFFFFu); put32(z, 0xFFFFFFFFu);
            put16(z, static_cast<uint32_t>(nm.size()));
            put16(z, static_cast<uint32_t>(ex.size()));
            z.insert(z.end(), nm.begin(), nm.end());
            z.insert(z.end(), ex.begin(), ex.end());
            z.insert(z.end(), jpgDummy.begin(), jpgDummy.end());
            uint32_t cdOff = static_cast<uint32_t>(z.size());
            put32(z, 0x02014b50);
            put16(z, 45); put16(z, 45); put16(z, 0); put16(z, 0); put16(z, 0);
            put16(z, 0x21);
            put32(z, crc); put32(z, 0xFFFFFFFFu); put32(z, 0xFFFFFFFFu);
            put16(z, static_cast<uint32_t>(nm.size()));
            put16(z, static_cast<uint32_t>(ex.size()));
            put16(z, 0); put16(z, 0); put16(z, 0); put32(z, 0); put32(z, 0);
            z.insert(z.end(), nm.begin(), nm.end());
            z.insert(z.end(), ex.begin(), ex.end());
            uint32_t cdSize = static_cast<uint32_t>(z.size()) - cdOff;
            put32(z, 0x06054b50);
            put16(z, 0); put16(z, 0); put16(z, 1); put16(z, 1);
            put32(z, cdSize); put32(z, cdOff); put16(z, 0);
            std::wstring zpath = tdir + L"zip64extra.uvz";
            Check(WriteFileBytes(zpath, z.data(), z.size()), "zip64: extra-field fixture written");
            std::wstring err;
            auto zb = OpenBook(zpath, err);
            Check(zb != nullptr && zb->pages.size() == 1, "zip64: extra-field entry opens");
            if (zb) {
                std::vector<uint8_t> page;
                Check(zb->ReadPage(0, page) && page == jpgDummy,
                      "zip64: extra-field page bytes ok");
            }
            DeleteFileW(zpath.c_str());

            // (a) 稀疏大包：中央目录放在 2GB 之外，ZIP64 EOCD + locator 定位
            std::wstring bpath = tdir + L"zip64big.uvz";
            HANDLE hf = CreateFileW(bpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
            Check(hf != INVALID_HANDLE_VALUE, "zip64: big fixture created");
            if (hf != INVALID_HANDLE_VALUE) {
                BookInfoData info;
                info.kv.push_back({L"书名", L"ZIP64大包测试书"});
                std::vector<uint8_t> infoBytes = WriteBookInfo(info);
                struct LE {
                    std::string name;
                    std::vector<uint8_t> data;
                    uint32_t crc = 0;
                    uint64_t off = 0;
                };
                std::vector<LE> les = {{"BookInfo.dat", infoBytes}, {"000001.pdg", jpgDummy}};
                std::vector<uint8_t> head;
                for (auto& e : les) {
                    e.off = head.size();
                    e.crc = mz_crc32(MZ_CRC32_INIT, e.data.data(), e.data.size());
                    put32(head, 0x04034b50);
                    put16(head, 45); put16(head, 0); put16(head, 0); put16(head, 0);
                    put16(head, 0x21);
                    put32(head, e.crc);
                    put32(head, static_cast<uint32_t>(e.data.size()));
                    put32(head, static_cast<uint32_t>(e.data.size()));
                    put16(head, static_cast<uint32_t>(e.name.size())); put16(head, 0);
                    head.insert(head.end(), e.name.begin(), e.name.end());
                    head.insert(head.end(), e.data.begin(), e.data.end());
                }
                DWORD wr = 0;
                WriteFile(hf, head.data(), static_cast<DWORD>(head.size()), &wr, nullptr);
                const uint64_t kCdOff = 0x84000000ull; // 2.06 GiB > 2 GB
                LARGE_INTEGER seekTo{};
                seekTo.QuadPart = static_cast<LONGLONG>(kCdOff);
                SetFilePointerEx(hf, seekTo, nullptr, FILE_BEGIN);
                std::vector<uint8_t> tail;
                for (auto& e : les) {
                    put32(tail, 0x02014b50);
                    put16(tail, 45); put16(tail, 45); put16(tail, 0); put16(tail, 0);
                    put16(tail, 0); put16(tail, 0x21);
                    put32(tail, e.crc);
                    put32(tail, static_cast<uint32_t>(e.data.size()));
                    put32(tail, static_cast<uint32_t>(e.data.size()));
                    put16(tail, static_cast<uint32_t>(e.name.size()));
                    put16(tail, 0); put16(tail, 0); put16(tail, 0); put16(tail, 0);
                    put32(tail, 0);
                    put32(tail, static_cast<uint32_t>(e.off));
                    tail.insert(tail.end(), e.name.begin(), e.name.end());
                }
                uint64_t cdSize = tail.size();
                uint64_t z64Off = kCdOff + cdSize;
                put32(tail, 0x06064b50); // ZIP64 EOCD
                put64(tail, 44);
                put16(tail, 45); put16(tail, 45);
                put32(tail, 0); put32(tail, 0);
                put64(tail, les.size()); put64(tail, les.size());
                put64(tail, cdSize); put64(tail, kCdOff);
                put32(tail, 0x07064b50); // ZIP64 locator
                put32(tail, 0);
                put64(tail, z64Off);
                put32(tail, 1);
                put32(tail, 0x06054b50); // 经典 EOCD（哨兵值）
                put16(tail, 0); put16(tail, 0);
                put16(tail, 0xFFFF); put16(tail, 0xFFFF);
                put32(tail, 0xFFFFFFFFu); put32(tail, 0xFFFFFFFFu);
                put16(tail, 0);
                WriteFile(hf, tail.data(), static_cast<DWORD>(tail.size()), &wr, nullptr);
                CloseHandle(hf);
                std::wstring err2;
                auto bb = OpenBook(bpath, err2);
                Check(bb != nullptr, "zip64: >2GB sparse package opens");
                if (bb) {
                    Check(bb->title == L"ZIP64大包测试书" && bb->pages.size() == 1,
                          "zip64: big package title/pages");
                    std::vector<uint8_t> page;
                    Check(bb->ReadPage(0, page) && page == jpgDummy,
                          "zip64: big package page bytes");
                } else {
                    std::printf("  zip64 big open err: %s\n", EncodeUtf8(err2).c_str());
                }
                HealthReport hr = RunHealthCheck(bpath);
                Check(hr.sourceOk, "zip64: big package health ok");
                DeleteFileW(bpath.c_str());
            }
        }

        // ---------- Unicode：生僻字 + 特殊字符路径 ----------
        {
            std::wstring dir = tdir + L"uvz_\U00010348\U0001F984_@#&x\\";
            BOOL mkd = CreateDirectoryW(dir.c_str(), nullptr);
            DWORD mkErr = GetLastError();
            bool w1 = WriteFileBytes(dir + L"cov001.pdg", jpgDummy.data(), jpgDummy.size());
            bool w2 = WriteFileBytes(dir + L"000001.pdg", jpgDummy.data(), jpgDummy.size());
            std::wstring err;
            auto ub = OpenBook(dir, err);
            if (!ub || ub->pages.size() != 2)
                std::printf("  unicode diag: mkdir=%d gle=%lu w1=%d w2=%d err=%s\n", (int)mkd,
                            (unsigned long)mkErr, (int)w1, (int)w2, EncodeUtf8(err).c_str());
            Check(ub != nullptr && ub->pages.size() == 2,
                  "unicode: rare-char folder book opens");
            std::wstring ini = tdir + L"uni.ini";
            DeleteFileW(ini.c_str());
            SaveBookLastPage(ini, dir, 5);
            Check(LoadBookLastPage(ini, dir) == 5, "unicode: last-page INI roundtrip");
            MruList mru;
            mru.Add(dir);
            SaveMru(ini, mru);
            MruList mru2 = LoadMru(ini);
            Check(mru2.items.size() == 1 && mru2.items[0] == dir,
                  "unicode: MRU roundtrip not garbled");
            DeleteFileW((dir + L"cov001.pdg").c_str());
            DeleteFileW((dir + L"000001.pdg").c_str());
            RemoveDirectoryW(dir.c_str());
            DeleteFileW(ini.c_str());
        }

        RemoveDirectoryW(tdir.c_str());
    }

    // ---------- 三期第一块：OCR 子系统纯逻辑 ----------
    {
        int maj = -1, min = -1;
        Check(ParsePackVersion(L"1.0", maj, min) && maj == 1 && min == 0,
              "ocr: pack version 1.0 parses");
        Check(ParsePackVersion(L" 2.3.9", maj, min) && maj == 2 && min == 3,
              "ocr: pack version trims space and reads major.minor");
        Check(!ParsePackVersion(L"abc", maj, min), "ocr: pack version rejects text");
        Check(!ParsePackVersion(L"1.", maj, min), "ocr: pack version rejects dangling dot");

        wchar_t ocrTmp[MAX_PATH];
        GetTempPathW(MAX_PATH, ocrTmp);
        std::wstring obase = std::wstring(ocrTmp) + L"uvz_ocr_probe\\";
        CreateDirectoryW(obase.c_str(), nullptr);
        OcrPackProbe miss = ProbeOcrPack(obase);
        Check(!miss.present && !miss.dirExists && miss.version.empty(),
              "ocr: pack probe missing dir");
        std::wstring opack = obase + L"ocrpack";
        CreateDirectoryW(opack.c_str(), nullptr);
        OcrPackProbe noVer = ProbeOcrPack(obase);
        Check(!noVer.present && noVer.dirExists, "ocr: pack probe dir without version file");
        const char badVer[] = "x.y\n";
        WriteFileBytes(opack + L"\\version.txt", reinterpret_cast<const uint8_t*>(badVer),
                       sizeof(badVer) - 1);
        OcrPackProbe bad = ProbeOcrPack(obase);
        Check(!bad.present && bad.dirExists && bad.version.empty(),
              "ocr: pack probe bad version file");
        const char v2[] = "2.0\n";
        WriteFileBytes(opack + L"\\version.txt", reinterpret_cast<const uint8_t*>(v2),
                       sizeof(v2) - 1);
        OcrPackProbe wrongMajor = ProbeOcrPack(obase);
        Check(!wrongMajor.present && wrongMajor.version == L"2.0",
              "ocr: pack probe major mismatch reported");
        const char v1[] = "1.2\n";
        WriteFileBytes(opack + L"\\version.txt", reinterpret_cast<const uint8_t*>(v1),
                       sizeof(v1) - 1);
        OcrPackProbe good = ProbeOcrPack(obase);
        Check(good.present && good.dirExists && good.version == L"1.2",
              "ocr: pack probe accepts major 1");
        DeleteFileW((opack + L"\\version.txt").c_str());
        RemoveDirectoryW(opack.c_str());
        RemoveDirectoryW(obase.c_str());

        std::vector<OcrWord> words = {{{10, 20, 30, 44}, L" Hello ", -1.0f},
                                      {{40, 18, 55, 40}, L"world", -1.0f},
                                      {{0, 0, 0, 0}, L"skip", -1.0f}};
        OcrBox uni = UnionBoxes(words);
        Check(uni.x0 == 10 && uni.y0 == 18 && uni.x1 == 55 && uni.y1 == 44,
              "ocr: union boxes skips empty word boxes");
        Check(ComposeLineText(words, false) == L"Hello world skip",
              "ocr: compose line text spaces non-CJK words");
        std::vector<OcrWord> cjkWords = {{{0, 0, 10, 10}, L"中文", -1.0f},
                                         {{10, 0, 20, 10}, L"识别", -1.0f}};
        Check(ComposeLineText(cjkWords, true) == L"中文识别",
              "ocr: compose line text joins CJK words directly");

        std::vector<OcrLine> tall(10), wide(10);
        for (int i = 0; i < 10; ++i) {
            tall[static_cast<size_t>(i)].box = {i * 30, 0, i * 30 + 10, 100};
            wide[static_cast<size_t>(i)].box = {0, i * 30, 100, i * 30 + 10};
        }
        Check(DetectVerticalPage(tall), "ocr: vertical page detected from tall lines");
        Check(!DetectVerticalPage(wide), "ocr: horizontal page not called vertical");

        std::vector<OcrLine> hlines = {
            {{100, 0, 200, 20}, L"r1b", -1.0f, {}, false, -1, 0},
            {{0, 100, 100, 120}, L"r2a", -1.0f, {}, false, -1, 0},
            {{0, 0, 90, 20}, L"r1a", -1.0f, {}, false, -1, 0},
        };
        SortReadingOrder(hlines, false);
        Check(hlines.size() == 3 && hlines[0].text == L"r1a" && hlines[1].text == L"r1b" &&
                  hlines[2].text == L"r2a" && hlines[2].order == 2,
              "ocr: horizontal reading order groups rows then x");

        std::vector<OcrLine> vlines = {
            {{100, 100, 120, 200}, L"left-b", -1.0f, {}, false, -1, 0},
            {{300, 100, 320, 200}, L"right-b", -1.0f, {}, false, -1, 0},
            {{100, 0, 120, 90}, L"left-a", -1.0f, {}, false, -1, 0},
            {{300, 0, 320, 90}, L"right-a", -1.0f, {}, false, -1, 0},
        };
        SortReadingOrder(vlines, true);
        Check(vlines.size() == 4 && vlines[0].text == L"right-a" &&
                  vlines[1].text == L"right-b" && vlines[2].text == L"left-a" &&
                  vlines[3].text == L"left-b" && vlines[0].vertical,
              "ocr: vertical reading order runs right to left, top to bottom");

        OcrPageResult para;
        para.lines = {
            {{0, 0, 100, 20}, L"abc", -1.0f, {}, false, -1, 0},
            {{0, 30, 90, 50}, L"def", -1.0f, {}, false, -1, 1},
            {{0, 100, 100, 120}, L"X", -1.0f, {}, false, -1, 2},
            {{50, 130, 140, 150}, L"Y", -1.0f, {}, false, -1, 3},
        };
        MergeParagraphs(para);
        Check(para.blocks.size() == 3 && para.lines[0].blockId == 0 &&
                  para.lines[1].blockId == 0 && para.lines[2].blockId == 1 &&
                  para.lines[3].blockId == 2,
              "ocr: paragraph merge splits on large gap and indent");
        Check(para.blocks[0].box.x0 == 0 && para.blocks[0].box.y0 == 0 &&
                  para.blocks[0].box.x1 == 100 && para.blocks[0].box.y1 == 50 &&
                  para.blocks[0].paraId == 0,
              "ocr: paragraph block box is line union");
        Check(BuildPlainText(para) == L"abcdef\r\n\r\nX\r\n\r\nY",
              "ocr: plain text joins wrapped lines and separates paragraphs");

        OcrPageResult vpara;
        vpara.vertical = true;
        vpara.lines = {
            {{200, 0, 220, 100}, L"A", -1.0f, {}, true, -1, 0},
            {{170, 0, 190, 90}, L"B", -1.0f, {}, true, -1, 1},
            {{100, 0, 120, 100}, L"C", -1.0f, {}, true, -1, 2},
        };
        MergeParagraphs(vpara);
        Check(vpara.blocks.size() == 2 && vpara.lines[1].blockId == 0 &&
                  vpara.lines[2].blockId == 1,
              "ocr: vertical paragraph merge follows column gaps");

        OcrPageResult noBlocks;
        noBlocks.lines = {{{0, 0, 10, 10}, L"one", -1.0f, {}, false, -1, 0},
                          {{0, 20, 10, 30}, L"two", -1.0f, {}, false, -1, 1}};
        Check(BuildPlainText(noBlocks) == L"one\r\ntwo",
              "ocr: plain text without blocks falls back to lines");

        OcrCoordXform identity;
        identity.srcW = identity.rotW = 100;
        identity.srcH = identity.rotH = 100;
        OcrBox idb = MapBoxToSource(identity, {10, 20, 30, 40});
        Check(idb.x0 == 10 && idb.y0 == 20 && idb.x1 == 30 && idb.y1 == 40,
              "ocr: coordinate map identity");
        OcrCoordXform crop = identity;
        crop.offX = 10;
        crop.offY = 20;
        OcrBox cb = MapBoxToSource(crop, {0, 0, 10, 10});
        Check(cb.x0 == 10 && cb.y0 == 20 && cb.x1 == 20 && cb.y1 == 30,
              "ocr: coordinate map adds crop offset");
        OcrCoordXform scaled = identity;
        scaled.inScale = 0.5;
        OcrBox sb = MapBoxToSource(scaled, {10, 10, 20, 20});
        Check(sb.x0 == 20 && sb.y0 == 20 && sb.x1 == 40 && sb.y1 == 40,
              "ocr: coordinate map undoes OCR downscale");

        OcrCoordXform r90;
        r90.srcW = 100; r90.srcH = 200; r90.rotW = 200; r90.rotH = 100; r90.rotDeg = 90;
        OcrBox f90 = MapBoxFromSource(r90, {0, 0, 10, 20});
        Check(f90.x0 == 180 && f90.y0 == 0 && f90.x1 == 200 && f90.y1 == 10,
              "ocr: coordinate forward map rotates 90 degrees");
        OcrBox b90 = MapBoxToSource(r90, f90);
        Check(b90.x0 == 0 && b90.y0 == 0 && b90.x1 == 10 && b90.y1 == 20,
              "ocr: coordinate map round-trips 90 degrees");
        OcrCoordXform r180;
        r180.srcW = 100; r180.srcH = 80; r180.rotW = 100; r180.rotH = 80; r180.rotDeg = 180;
        OcrBox f180 = MapBoxFromSource(r180, {10, 10, 20, 30});
        Check(f180.x0 == 80 && f180.y0 == 50 && f180.x1 == 90 && f180.y1 == 70,
              "ocr: coordinate forward map rotates 180 degrees");
        OcrCoordXform r270;
        r270.srcW = 100; r270.srcH = 200; r270.rotW = 200; r270.rotH = 100; r270.rotDeg = 270;
        OcrBox f270 = MapBoxFromSource(r270, {0, 0, 10, 20});
        Check(f270.x0 == 0 && f270.y0 == 90 && f270.x1 == 20 && f270.y1 == 100,
              "ocr: coordinate forward map rotates 270 degrees");
        OcrBox rt = MapBoxToSource(r270, MapBoxFromSource(r270, {15, 25, 45, 60}));
        Check(rt.x0 == 15 && rt.y0 == 25 && rt.x1 == 45 && rt.y1 == 60,
              "ocr: coordinate map round-trips 270 degrees");

        int ow = 0, oh = 0;
        double osc = 0.0;
        CalcOcrDownscale(4000, 2000, 2000, ow, oh, osc);
        Check(ow == 2000 && oh == 1000 && osc == 0.5, "ocr: downscale caps longest side");
        CalcOcrDownscale(800, 600, 2000, ow, oh, osc);
        Check(ow == 800 && oh == 600 && osc == 1.0, "ocr: downscale never upscales");

        // 三期第二块：组件包实体引擎的存在性口径（文件级）。
        PackOcrEngine engEmpty(L"Z:\\uvz-nonexistent-ocrpack", 4, L"1.0");
        Check(!engEmpty.Available() &&
                  engEmpty.DisplayName() == L"PP-OCR 组件包 1.0（v4 mobile）",
              "ocr160: pack engine unavailable without model files");
        PixImage tiny;
        tiny.w = tiny.h = 1;
        tiny.px.assign(1, 0xFFFFFFFFu);
        OcrPageResult engOut;
        std::wstring engErr;
        Check(!engEmpty.Recognize(tiny, engOut, engErr) && !engErr.empty(),
              "ocr160: pack engine reports missing models honestly");

        OcrPackProbe present;
        present.present = true;
        present.dirExists = true;
        present.version = L"1.0";
        OcrEngineStatus byPack = SummarizeOcrEngines(present, true, L"Windows 系统 OCR（简体中文）");
        Check(byPack.active == OcrEngineKind::Pack && byPack.activeVariant == 4 &&
                  byPack.statusLine == L"当前引擎：PP-OCR 组件包 1.0（v4 mobile）",
              "ocr: engine summary prefers present pack");
        OcrEngineStatus wantV5NoModel =
            SummarizeOcrEngines(present, true, L"Windows 系统 OCR（简体中文）", OcrVariantPref::V5);
        Check(wantV5NoModel.active == OcrEngineKind::Pack && wantV5NoModel.activeVariant == 4 &&
                  wantV5NoModel.statusLine.find(L"已回落 v4") != std::wstring::npos,
              "ocr160: v5 preference falls back to v4 without v5 models");
        OcrPackProbe present5 = present;
        present5.v5Present = true;
        OcrEngineStatus wantV5 =
            SummarizeOcrEngines(present5, true, L"Windows 系统 OCR（简体中文）", OcrVariantPref::V5);
        Check(wantV5.active == OcrEngineKind::Pack && wantV5.activeVariant == 5 &&
                  wantV5.statusLine == L"当前引擎：PP-OCR 组件包 1.0（v5 mobile）",
              "ocr160: v5 preference activates v5 when models present");
        OcrEngineStatus wantSys =
            SummarizeOcrEngines(present, true, L"Windows 系统 OCR（简体中文）", OcrVariantPref::System);
        Check(wantSys.active == OcrEngineKind::System &&
                  wantSys.statusLine.find(L"设置中指定") != std::wstring::npos,
              "ocr160: system preference wins over present pack");
        OcrEngineStatus wantV4NoPack =
            SummarizeOcrEngines(OcrPackProbe(), true, L"Windows 系统 OCR（简体中文）",
                                OcrVariantPref::V4);
        Check(wantV4NoPack.active == OcrEngineKind::System &&
                  wantV4NoPack.statusLine.find(L"已回落系统 OCR") != std::wstring::npos,
              "ocr160: v4 preference falls back to system without pack");
        OcrEngineStatus bySys = SummarizeOcrEngines(OcrPackProbe(), true,
                                                    L"Windows 系统 OCR（简体中文）");
        Check(bySys.active == OcrEngineKind::System &&
                  bySys.statusLine == L"当前引擎：Windows 系统 OCR（简体中文）",
              "ocr: engine summary falls back to system OCR");
        OcrEngineStatus byNone = SummarizeOcrEngines(OcrPackProbe(), false, L"");
        Check(byNone.active == OcrEngineKind::None &&
                  byNone.statusLine == L"当前引擎：无可用引擎（系统 OCR 不可用，未检测到组件包）",
              "ocr: engine summary states no-engine case");
    }

    // ---------- 三期第二块 v1.6.0：组件包管线 / 批量数据层 / 可搜索 PDF ----------
    {
        // 半偶舍入与 round32（Python/numpy 口径）。
        Check(RoundHalfEven(62.5) == 62 && RoundHalfEven(63.5) == 64 &&
                  RoundHalfEven(0.5) == 0 && RoundHalfEven(1.5) == 2 &&
                  RoundHalfEven(-2.5) == -2,
              "ocr160: half-even rounding matches python round");
        Check(Round32HalfEven(2000) == 1984 && Round32HalfEven(2016) == 2016 &&
                  Round32HalfEven(1414) == 1408,
              "ocr160: round32 uses half-even quotient");

        // 检测几何链：定版样本尺寸（2480x3508）与基准一致（1408x1984）。
        DetPlan planA = CalcDetPlan(2480, 3508);
        Check(planA.workW == 1408 && planA.workH == 1984 && planA.padTop == 0 &&
                  planA.detW == 1408 && planA.detH == 1984,
              "ocr160: det plan matches bench geometry for derm page");
        Check(std::fabs(planA.ratioW - 2480.0 / 1408.0) < 1e-9 &&
                  std::fabs(planA.ratioH - 3508.0 / 1984.0) < 1e-9,
              "ocr160: det plan ratios are orig/new");
        DetPlan planB = CalcDetPlan(800, 600);
        Check(planB.workW == 800 && planB.workH == 600 && planB.detW == 992 &&
                  planB.detH == 736,
              "ocr160: det plan upscales small pages to min side 736");
        DetPlan planC = CalcDetPlan(4000, 100);
        Check(planC.workW == 1984 && planC.workH == 64 && planC.padTop == 216 &&
                  planC.padH == 496,
              "ocr160: det plan letterboxes extreme wide pages");

        // 双线性缩放：2x2 -> 1x1 取四像素均值（OpenCV 映射口径）。
        PixImage two;
        two.w = two.h = 2;
        two.px = {0xFF000000u, 0xFF640000u, 0xFFC80000u, 0xFFFF0000u}; // R: 0,100,200,255
        PixImage one = ResizeBilinear(two, 1, 1);
        Check(one.w == 1 && ((one.px[0] >> 16) & 0xFF) == 139,
              "ocr160: bilinear 2x2->1x1 averages the four pixels");
        PixImage ident = ResizeBilinear(two, 2, 2);
        Check(ident.px == two.px, "ocr160: bilinear identity at same size");

        // DB 后处理合成夹具（64x64 概率图）。
        DetPlan synPlan;
        synPlan.inW = synPlan.inH = 64;
        synPlan.workW = synPlan.workH = 64;
        synPlan.padW = synPlan.padH = 64;
        synPlan.detW = synPlan.detH = 64;
        auto mkProb = [&](double val, int x0, int y0, int x1, int y1) {
            std::vector<float> prob(64 * 64, 0.0f);
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x)
                    prob[static_cast<size_t>(y) * 64 + x] = static_cast<float>(val);
            return prob;
        };
        std::vector<Quad> q1 = DbPostProcess(mkProb(0.9, 10, 20, 40, 30), 64, 64, synPlan);
        Check(q1.size() == 1, "ocr160: db post finds the single blob");
        if (q1.size() == 1) {
            double w = q1[0].AabbW(), h = q1[0].AabbH();
            Check(w >= 40 && w <= 45 && h >= 20 && h <= 25,
                  "ocr160: db post unclip expands the box by area*1.6/perimeter");
        }
        Check(DbPostProcess(mkProb(0.4, 10, 20, 40, 30), 64, 64, synPlan).empty(),
              "ocr160: db post drops blobs below box score 0.5");
        Check(DbPostProcess(mkProb(0.9, 10, 20, 11, 21), 64, 64, synPlan).empty(),
              "ocr160: db post drops tiny blobs below min size");
        std::vector<float> twoBlobs = mkProb(0.9, 5, 5, 20, 12);
        {
            std::vector<float> extra = mkProb(0.9, 35, 40, 55, 48);
            for (size_t i = 0; i < twoBlobs.size(); ++i)
                twoBlobs[i] = std::max(twoBlobs[i], extra[i]);
        }
        Check(DbPostProcess(twoBlobs, 64, 64, synPlan).size() == 2,
              "ocr160: db post separates two blobs");

        // 透视裁剪：恒等四边形原样采样；高框触发 rot90。
        PixImage grid;
        grid.w = grid.h = 8;
        grid.px.resize(64);
        for (int i = 0; i < 64; ++i)
            grid.px[static_cast<size_t>(i)] = 0xFF000000u | (static_cast<uint32_t>(i) << 16);
        Quad full;
        full.p = {0, 0, 8, 0, 8, 8, 0, 8};
        PixImage cropId = WarpQuadCrop(grid, full);
        Check(cropId.w == 8 && cropId.h == 8 && cropId.px == grid.px,
              "ocr160: warp crop identity quad samples source exactly");
        PixImage tall;
        tall.w = 4;
        tall.h = 8;
        tall.px.resize(32);
        for (int i = 0; i < 32; ++i)
            tall.px[static_cast<size_t>(i)] = 0xFF000000u | (static_cast<uint32_t>(i) << 16);
        Quad tallQ;
        tallQ.p = {0, 0, 4, 0, 4, 8, 0, 8};
        PixImage cropRot = WarpQuadCrop(tall, tallQ);
        Check(cropRot.w == 8 && cropRot.h == 4 &&
                  cropRot.px[0] == tall.px[3] && cropRot.px[7] == tall.px[31],
              "ocr160: warp crop rotates tall boxes 90 degrees CCW");

        // CTC 贪心解码：去重、去 blank、空格类、置信度均值。
        std::vector<std::wstring> dict = {L"a", L"b", L"c"};
        float probs[6 * 5] = {};
        auto setRow = [&](int t, int idx, float v) {
            for (int c = 0; c < 5; ++c) probs[t * 5 + c] = 0.01f;
            probs[t * 5 + idx] = v;
        };
        setRow(0, 1, 0.9f); setRow(1, 1, 0.8f); setRow(2, 0, 0.7f);
        setRow(3, 2, 0.6f); setRow(4, 2, 0.5f); setRow(5, 4, 0.4f);
        CtcResult dec = CtcGreedyDecode(probs, 6, 5, dict);
        Check(dec.text == L"ab " && std::fabs(dec.conf - (0.9 + 0.6 + 0.4) / 3.0) < 1e-6,
              "ocr160: ctc decode dedupes, drops blanks, averages confidence");
        float blankProbs[2 * 5] = {};
        blankProbs[0] = 0.9f; blankProbs[5] = 0.8f;
        CtcResult decEmpty = CtcGreedyDecode(blankProbs, 2, 5, dict);
        Check(decEmpty.text.empty() && decEmpty.conf == 0.0,
              "ocr160: ctc decode of all-blank is empty with zero confidence");

        // 模型文件探测：临时目录里摆假三件套 + 假 DLL。
        wchar_t tmpDir[MAX_PATH];
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring packDir = std::wstring(tmpDir) + L"uvz_ocrpack_test";
        CreateDirectoryW(packDir.c_str(), nullptr);
        CreateDirectoryW((packDir + L"\\models").c_str(), nullptr);
        auto writeDummy = [&](const std::wstring& path) {
            std::vector<uint8_t> b = {0x4D, 0x5A};
            WriteWholeFile(path, b);
        };
        writeDummy(packDir + L"\\models\\ch_PP-OCRv4_det_infer.onnx");
        writeDummy(packDir + L"\\models\\ch_ppocr_mobile_v2.0_cls_infer.onnx");
        writeDummy(packDir + L"\\models\\ch_PP-OCRv4_rec_infer.onnx");
        writeDummy(packDir + L"\\onnxruntime.dll");
        Check(ProbePackModelSet(packDir, 4).complete &&
                  !ProbePackModelSet(packDir, 5).complete,
              "ocr160: pack model probe follows the v4/v5 layout");
        PackOcrEngine engFake(packDir, 4, L"1.0");
        Check(engFake.Available(), "ocr160: pack engine available when files complete");
        PixImage tinyImg;
        tinyImg.w = tinyImg.h = 1;
        tinyImg.px.assign(1, 0xFFFFFFFFu);
        OcrPageResult fakeOut;
        std::wstring fakeErr;
        Check(!engFake.Recognize(tinyImg, fakeOut, fakeErr) &&
                  fakeErr.find(L"onnxruntime.dll") != std::wstring::npos,
              "ocr160: pack engine reports unloadable runtime honestly");

        // JSON 往返（= jsonl 行 = 缓存页格式）。
        OcrBatchPage bp;
        bp.res.dispPage = 3;
        bp.res.srcPage = 2;
        bp.res.imgW = 1408;
        bp.res.imgH = 1984;
        bp.res.engineName = L"PP-OCR 组件包 1.0（v4 mobile）";
        bp.pageImgW = 2480;
        bp.pageImgH = 3508;
        bp.dpiX = 300;
        bp.dpiY = 300;
        bp.variant = 4;
        OcrLine jl1;
        jl1.box = {10, 20, 300, 44};
        jl1.text = L"皮肤\"科学\\绪论";
        jl1.conf = 0.98f;
        jl1.blockId = 0;
        OcrLine jl2;
        jl2.box = {10, 50, 280, 74};
        jl2.text = L"第二行";
        jl2.conf = 0.5f;
        jl2.blockId = 0;
        bp.res.lines = {jl1, jl2};
        OcrBatchPage bpBack;
        Check(ParseBatchPageJson(SerializeBatchPageJson(bp), bpBack) &&
                  bpBack.res.dispPage == 3 && bpBack.res.imgW == 1408 &&
                  bpBack.pageImgW == 2480 && bpBack.variant == 4 &&
                  bpBack.res.lines.size() == 2 &&
                  bpBack.res.lines[0].text == jl1.text &&
                  std::fabs(bpBack.res.lines[0].conf - 0.98f) < 1e-4 &&
                  bpBack.res.blocks.size() == 1 && bpBack.res.blocks[0].lineIdx.size() == 2,
              "ocr160: batch page json round-trips with paragraph intact");
        std::string jsonl = BuildJsonl({bp, bp});
        Check(!jsonl.empty() && jsonl.back() == '\n' &&
                  std::count(jsonl.begin(), jsonl.end(), '\n') == 2,
              "ocr160: jsonl emits one line per page");

        // 按书缓存往返。
        std::wstring cacheDir = OcrCacheDir(std::wstring(tmpDir) + L"uvzprog", L"D:\\Books\\Test Book.uvz");
        Check(OcrBookKey(L"D:\\Books\\Test Book.uvz") == OcrBookKey(L"d:/books/test book.uvz/") &&
                  OcrBookKey(L"D:\\Books\\Test Book.uvz") != OcrBookKey(L"D:\\Books\\Other.uvz"),
              "ocr160: cache key is path-normalized and book-specific");
        OcrCacheMeta meta;
        meta.bookPath = L"D:\\Books\\Test Book.uvz";
        meta.variant = 4;
        meta.packVersion = L"1.0";
        meta.pageCount = 12;
        Check(SaveOcrCacheMeta(cacheDir, meta), "ocr160: cache meta saves");
        OcrCacheMeta metaBack;
        Check(LoadOcrCacheMeta(cacheDir, metaBack) && metaBack.bookPath == meta.bookPath &&
                  metaBack.variant == 4 && metaBack.pageCount == 12,
              "ocr160: cache meta round-trips");
        Check(SaveOcrCachedPage(cacheDir, bp), "ocr160: cached page saves");
        OcrBatchPage cachedBack;
        Check(LoadOcrCachedPage(cacheDir, 3, cachedBack) &&
                  cachedBack.res.lines.size() == 2,
              "ocr160: cached page round-trips");
        OcrBatchPage missPage;
        Check(!LoadOcrCachedPage(cacheDir, 7, missPage),
              "ocr160: cache miss reports false for breakpoint resume");

        // 忽略区域：格式往返 + 交叠过滤（源页 1000x1000 恒等 xform）。
        std::vector<IgnoreRect> regs = {{0, 0, 1000, 60}, {100, 900, 900, 1000}};
        std::vector<IgnoreRect> regsBack;
        Check(ParseIgnoreRects(FormatIgnoreRects(regs), regsBack) && regsBack == regs,
              "ocr160: ignore rects format round-trips");
        OcrPageResult igRes;
        igRes.xform.srcW = igRes.xform.rotW = 1000;
        igRes.xform.srcH = igRes.xform.rotH = 1000;
        OcrLine hdr;
        hdr.box = {0, 0, 1000, 50};
        hdr.text = L"页眉文字";
        OcrLine half;
        half.box = {0, 40, 1000, 80};
        half.text = L"半交叠行";
        OcrLine body;
        body.box = {0, 100, 1000, 130};
        body.text = L"正文行";
        igRes.lines = {hdr, half, body};
        int droppedN = FilterIgnoredLines(igRes, regs);
        Check(droppedN == 2 && igRes.lines.size() == 1 &&
                  igRes.lines[0].text == L"正文行",
              "ocr160: ignore filter drops full and half overlapped lines only");

        // 目录页解析：编号层级、续行合并、待定页码回填、页码补给。
        OcrPageResult tocRes;
        tocRes.imgW = 1000;
        tocRes.imgH = 1400;
        auto tocLine = [&](int x0, int y, const wchar_t* t) {
            OcrLine l;
            l.box = {x0, y, x0 + 800, y + 20};
            l.text = t;
            l.conf = 0.95f;
            return l;
        };
        tocRes.lines = {
            tocLine(100, 0, L"第一章 绪论 ............ 1"),
            tocLine(100, 40, L"1.1 研究背景 ...... 3"),
            tocLine(100, 80, L"第二章 方法"),
            tocLine(100, 120, L"2.1 实验设计 .... 25"),
            tocLine(100, 160, L"第三章 一个很长的"),
            tocLine(100, 200, L"标题下半 ......... 40"),
            tocLine(100, 240, L"第四章 结论"),
            tocLine(100, 280, L"........ 55"),
        };
        TocParseOut toc = ParseTocFromOcr(tocRes);
        Check(toc.entries.size() == 6, "ocr160: toc parse entry count");
        if (toc.entries.size() == 6) {
            Check(toc.entries[0].title == L"第一章 绪论" && toc.entries[0].page == 1 &&
                      toc.entries[0].depth == 1,
                  "ocr160: toc chapter entry with leader dots stripped");
            Check(toc.entries[1].title == L"1.1 研究背景" && toc.entries[1].page == 3 &&
                      toc.entries[1].depth == 2,
                  "ocr160: toc dotted numbering gives depth 2");
            Check(toc.entries[2].title == L"第二章 方法" && toc.entries[2].page == 25 &&
                      toc.entries[2].depth == 1,
                  "ocr160: toc pending page backfilled from next entry");
            Check(toc.entries[4].title == L"第三章 一个很长的标题下半" &&
                      toc.entries[4].page == 40,
                  "ocr160: toc continuation line merges into pending title");
            Check(toc.entries[5].title == L"第四章 结论" && toc.entries[5].page == 55,
                  "ocr160: toc number-only line donates its page");
        }
        Check(!toc.multiColumnSuspected, "ocr160: single column toc not flagged");
        OcrPageResult toc2Res;
        toc2Res.imgW = 1000;
        toc2Res.imgH = 1400;
        for (int i = 0; i < 3; ++i) {
            toc2Res.lines.push_back(tocLine(60, i * 40, L"左栏条目 .... 10"));
            toc2Res.lines.push_back(tocLine(600, i * 40 + 20, L"右栏条目 .... 20"));
        }
        Check(ParseTocFromOcr(toc2Res).multiColumnSuspected,
              "ocr160: two column toc flagged as suspected");

        // 可搜索 PDF：真 JPEG 页图 + 合成行 -> 写出后自有解析回读验证。
        {
            std::wstring openErr;
            auto book = OpenBook(uvzPath, openErr);
            Check(book != nullptr, "ocr160: reopen test book for search pdf");
            if (book && !book->pages.empty()) {
                std::vector<uint8_t> jpg;
                Check(book->ReadPage(0, jpg), "ocr160: read page jpeg for search pdf");
                PdfImageInfo info;
                Check(ProbeImageInfo(jpg, info) && info.isJpeg,
                      "ocr160: probe page jpeg info");
                OcrPageResult fakeRes;
                fakeRes.imgW = info.width;
                fakeRes.imgH = info.height;
                OcrLine fl;
                fl.box = {10, 10, std::max(20, info.width - 10), 40};
                fl.text = L"皮肤科学导论";
                fl.conf = 0.99f;
                fakeRes.lines = {fl};
                SearchPdfPage sp;
                sp.jpeg = jpg;
                sp.info = info;
                sp.res = &fakeRes;
                std::wstring outPdf = std::wstring(tmpDir) + L"uvz_ocr_search.pdf";
                DeleteFileW(outPdf.c_str());
                std::wstring perr;
                Check(WriteSearchablePdf(outPdf, L"测试书", L"作者", {sp}, perr),
                      "ocr160: searchable pdf writes");
                std::vector<uint8_t> pdf;
                Check(ReadFileBytes(outPdf, pdf) && pdf.size() > 100 &&
                          std::memcmp(pdf.data(), "%PDF", 4) == 0,
                      "ocr160: searchable pdf has header");
                std::string text(pdf.begin(), pdf.end());
                Check(text.find("beginbfchar") != std::string::npos &&
                          text.find("3 Tr") != std::string::npos,
                      "ocr160: searchable pdf carries tounicode cmap and invisible text");
                // 自有解析回读：bfchar 映射解码 Tj 十六进制串，应还原句子。
                std::map<int, std::wstring> cidText;
                {
                    // 只扫 ToUnicode CMap 区，避免页图 JPEG 二进制误命中。
                    size_t cmapBeg = text.find("begincmap");
                    size_t cmapEnd = text.find("endcmap");
                    std::string cmap = (cmapBeg != std::string::npos &&
                                        cmapEnd != std::string::npos)
                                           ? text.substr(cmapBeg, cmapEnd - cmapBeg)
                                           : text;
                    size_t pos = 0;
                    while (true) {
                        size_t a = cmap.find("\n<", pos);
                        if (a == std::string::npos) break;
                        size_t b = cmap.find('>', a);
                        if (b == std::string::npos) break;
                        std::string cidHex = cmap.substr(a + 2, b - a - 2);
                        size_t c = cmap.find("<", b);
                        size_t d = cmap.find('>', c);
                        if (c == std::string::npos || d == std::string::npos) break;
                        std::string valHex = cmap.substr(c + 1, d - c - 1);
                        if (cidHex.size() == 4 && valHex.size() == 4) {
                            int cid = std::stoi(cidHex, nullptr, 16);
                            int cp = std::stoi(valHex, nullptr, 16);
                            cidText[cid] = std::wstring(1, static_cast<wchar_t>(cp));
                        }
                        pos = b + 1;
                    }
                }
                std::wstring decoded;
                {
                    size_t tj = text.find(" Tm <");
                    Check(tj != std::string::npos, "ocr160: searchable pdf has text op");
                    if (tj != std::string::npos) {
                        size_t a = text.find('<', tj);
                        size_t b = text.find('>', a);
                        std::string hex = text.substr(a + 1, b - a - 1);
                        for (size_t i = 0; i + 4 <= hex.size(); i += 4) {
                            int cid = std::stoi(hex.substr(i, 4), nullptr, 16);
                            auto it = cidText.find(cid);
                            if (it != cidText.end()) decoded += it->second;
                        }
                    }
                }
                Check(decoded == L"皮肤科学导论",
                      "ocr160: searchable pdf text layer decodes to the sentence");
                size_t sx = text.rfind("startxref");
                Check(sx != std::string::npos &&
                          text.compare(std::stoul(text.substr(sx + 10)), 4, "xref") == 0,
                      "ocr160: searchable pdf xref offset points at xref table");
                DeleteFileW(outPdf.c_str());
            }
        }
    }

    // ---------- v1.2.0 高 DPI：度量缩放公式（main.cpp Scale() 的实码） ----------
    {
        Check(DpiScaleValue(23, 96) == 23, "dpi: 96 identity");
        Check(DpiScaleValue(0, 192) == 0, "dpi: zero stays zero");
        Check(DpiScaleValue(23, 144) == 35, "dpi: 23 @150% -> 35 (34.5 rounds up)");
        Check(DpiScaleValue(23, 120) == 29, "dpi: 23 @125% -> 29 (28.75)");
        Check(DpiScaleValue(74, 144) == 111, "dpi: 74 @150% -> 111");
        Check(DpiScaleValue(16, 192) == 32, "dpi: 16 @200% -> 32");
        Check(DpiScaleValue(27, 168) == 47, "dpi: 27 @175% -> 47 (47.25)");
        Check(DpiScaleValue(1, 144) == 2, "dpi: 1 @150% -> 2 (1.5 rounds up)");
        Check(DpiScaleValue(-3, 144) == -5, "dpi: negative rounds away from zero like MulDiv");
    }

    // ---------- v1.6.2 右下角图片读数：首显页 / 全序序号换算 / 文案 ----------
    {
        // 首显页：单页布局恒为本人
        Check(FirstShownPage(0, 10, false, true) == 0, "readout: single first page");
        Check(FirstShownPage(5, 10, false, false) == 5, "readout: single mid page");
        // 首显页：双页、首页单独（组 = [0] [1,2] [3,4] …）
        Check(FirstShownPage(0, 10, true, true) == 0, "readout: dual alone cover");
        Check(FirstShownPage(1, 10, true, true) == 1, "readout: dual alone p1 -> group head 1");
        Check(FirstShownPage(2, 10, true, true) == 1, "readout: dual alone p2 -> group head 1");
        Check(FirstShownPage(3, 10, true, true) == 3, "readout: dual alone p3 -> group head 3");
        Check(FirstShownPage(4, 10, true, true) == 3, "readout: dual alone p4 -> group head 3");
        Check(FirstShownPage(9, 10, true, true) == 9, "readout: dual alone last single");
        // 首显页：双页、首页不单独（组 = [0,1] [2,3] …）
        Check(FirstShownPage(0, 10, true, false) == 0, "readout: dual paired p0");
        Check(FirstShownPage(1, 10, true, false) == 0, "readout: dual paired p1 -> 0");
        Check(FirstShownPage(2, 10, true, false) == 2, "readout: dual paired p2");
        Check(FirstShownPage(3, 10, true, false) == 2, "readout: dual paired p3 -> 2");
        Check(FirstShownPage(9, 10, true, false) == 8, "readout: dual paired p9 -> 8");
        // 首显页：非法输入
        Check(FirstShownPage(-1, 10, true, true) == -1, "readout: negative cur invalid");
        Check(FirstShownPage(10, 10, false, true) == -1, "readout: cur == count invalid");
        Check(FirstShownPage(0, 0, false, true) == -1, "readout: empty book invalid");

        // 多段书：正文页号 -> 全书图片序列下标（Book::FindBodyPage + 1 起序号）
        struct StubBook : Book {
            bool ReadPage(size_t, std::vector<uint8_t>&) override { return false; }
        };
        StubBook sb;
        auto addSeg = [&sb](SegKind seg, int num, const wchar_t* name) {
            PageRef pr;
            pr.seg = seg;
            pr.number = num;
            pr.name = name;
            sb.pages.push_back(pr);
        };
        addSeg(SegKind::Cov, 1, L"cov001.pdg");
        addSeg(SegKind::Bok, 1, L"bok001.pdg");
        addSeg(SegKind::Leg, 1, L"leg001.pdg");
        addSeg(SegKind::Fow, 1, L"fow001.pdg");
        addSeg(SegKind::Toc, 1, L"!00001.pdg");
        addSeg(SegKind::Body, 1, L"000001.pdg");
        addSeg(SegKind::Body, 2, L"000002.pdg");
        addSeg(SegKind::Body, 3, L"000003.pdg");
        addSeg(SegKind::Att, 1, L"att001.pdg");
        addSeg(SegKind::Bac, 1, L"bac001.pdg");
        Check(static_cast<int>(sb.pages.size()) == 10, "readout: stub book total 10");
        Check(sb.FindBodyPage(1) == 5, "readout: body 1 at seq index 5 (image no 6)");
        Check(sb.FindBodyPage(3) == 7, "readout: body 3 at seq index 7 (image no 8)");
        Check(sb.FindBodyPage(4) == -1, "readout: missing body page -> -1");

        // 大书复刻（虚构页数）：正文前 7 张图、正文 180 页 -> 正文 100 = 全序 107 / 187
        StubBook big;
        for (int i = 0; i < 7; ++i) {
            PageRef pr;
            pr.seg = i == 0 ? SegKind::Cov : SegKind::Toc;
            pr.number = i + 1;
            big.pages.push_back(pr);
        }
        for (int n = 1; n <= 180; ++n) {
            PageRef pr;
            pr.seg = SegKind::Body;
            pr.number = n;
            big.pages.push_back(pr);
        }
        Check(static_cast<int>(big.pages.size()) == 187, "readout: replica book total 187");
        Check(big.FindBodyPage(100) + 1 == 107, "readout: replica body 100 -> image no 107");

        // 文案格式（原版式样：序号 / 总数 + 两空格 + W*H）
        Check(FormatImageReadout(107, 187, 1240, 1754, true) == L"107 / 187  1240*1754",
              "readout: format matches original viewer");
        Check(FormatImageReadout(4, 10, 800, 1131, true) == L"4 / 10  800*1131",
              "readout: format wp0 body page");
        Check(FormatImageReadout(4, 10, 0, 0, false) == L"4 / 10",
              "readout: format without dims");
        Check(FormatImageReadout(0, 10, 800, 1131, true).empty(),
              "readout: seq 0 invalid -> empty");
        Check(FormatImageReadout(11, 10, 800, 1131, true).empty(),
              "readout: seq > total invalid -> empty");

        // v3.1.4：读数带 DPI（横纵一致只写一个数；旧 5 参口径不变）。
        // v3.1.5：未知 DPI 显示横杠 "-"，不再省略该段。
        Check(FormatImageReadout(131, 517, 2304, 3296, true, 300, 300) ==
                  L"131 / 517  2304*3296  300dpi",
              "readout: dpi 300 appended");
        Check(FormatImageReadout(131, 517, 2304, 3296, true, 150, 150) ==
                  L"131 / 517  2304*3296  150dpi",
              "readout: dpi 150 pdf render");
        Check(FormatImageReadout(4, 10, 800, 1131, true, 300, 400) ==
                  L"4 / 10  800*1131  300x400dpi",
              "readout: dpi x/y differ");
        Check(FormatImageReadout(4, 10, 800, 1131, true, 0, 0) == L"4 / 10  800*1131  -",
              "readout: dpi unknown shows dash");
        Check(FormatImageReadout(4, 10, 800, 1131, true, 299.6, 299.6) ==
                  L"4 / 10  800*1131  300dpi",
              "readout: dpi rounded");

        // v3.1.5：源图像字节 DPI 解析（WIC 无元数据时的兜底）
        {
            double dx = 0, dy = 0;
            // JFIF APP0：units=1，300x300
            const std::vector<uint8_t> jfif = {
                0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46,
                0x00, 0x01, 0x01, 0x01, 0x01, 0x2C, 0x01, 0x2C, 0x00, 0x00};
            Check(ParseImageDpiFromBytes(jfif, dx, dy) && dx == 300.0 && dy == 300.0,
                  "dpi bytes: jfif 300");
            // JFIF APP0：units=2（点/厘米），120 dpcm → 304.8 dpi
            const std::vector<uint8_t> jfifCm = {
                0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46,
                0x00, 0x01, 0x01, 0x02, 0x00, 0x78, 0x00, 0x78, 0x00, 0x00};
            Check(ParseImageDpiFromBytes(jfifCm, dx, dy) &&
                      std::fabs(dx - 304.8) < 0.01 && std::fabs(dy - 304.8) < 0.01,
                  "dpi bytes: jfif dpcm -> dpi");
            // EXIF APP1：X/YResolution 300/1，单位英寸
            const std::vector<uint8_t> exif = {
                0xFF, 0xD8, 0xFF, 0xE1, 0x00, 0x4A, 0x45, 0x78, 0x69, 0x66,
                0x00, 0x00, 0x49, 0x49, 0x2A, 0x00, 0x08, 0x00, 0x00, 0x00,
                0x03, 0x00, 0x1A, 0x01, 0x05, 0x00, 0x01, 0x00, 0x00, 0x00,
                0x32, 0x00, 0x00, 0x00, 0x1B, 0x01, 0x05, 0x00, 0x01, 0x00,
                0x00, 0x00, 0x3A, 0x00, 0x00, 0x00, 0x28, 0x01, 0x03, 0x00,
                0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x2C, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
                0x2C, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
            Check(ParseImageDpiFromBytes(exif, dx, dy) && dx == 300.0 && dy == 300.0,
                  "dpi bytes: exif 300");
            // PNG pHYs：11811 像素/米 → 约 300 dpi
            const std::vector<uint8_t> png = {
                0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
                0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
                0x00, 0x00, 0x03, 0x20, 0x00, 0x00, 0x02, 0x58,
                0x08, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x09, 0x70, 0x48, 0x59,
                0x73, 0x00, 0x00, 0x2E, 0x23, 0x00, 0x00, 0x2E,
                0x23, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42,
                0x60, 0x82};
            Check(ParseImageDpiFromBytes(png, dx, dy) &&
                      std::fabs(dx - 300.0) < 0.01 && std::fabs(dy - 300.0) < 0.01,
                  "dpi bytes: png phys ~300");
            // 无密度信息的 JFIF（units=0）与垃圾数据 → 未找到
            const std::vector<uint8_t> jfifNoDpi = {
                0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46,
                0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
            Check(!ParseImageDpiFromBytes(jfifNoDpi, dx, dy),
                  "dpi bytes: jfif no density -> false");
            const std::vector<uint8_t> garbage = {0x00, 0x01, 0x02, 0x03};
            Check(!ParseImageDpiFromBytes(garbage, dx, dy),
                  "dpi bytes: garbage -> false");
            Check(!ParseImageDpiFromBytes(std::vector<uint8_t>(), dx, dy),
                  "dpi bytes: empty -> false");
        }

        // ---------- v3.1.6：剪贴板导入（显SS v6.0.3「复制书籍信息」格式） ----------
        {
            // fuzhi 样例：全角冒号分隔，含 内容简介、ss号小写、中图分类号、dxNumber、URL
            BookInfoData d;
            std::wstring clip =
                L"书名：测试书名\r\n"
                L"ss号：12345678\r\n"
                L"作者：张三\r\n"
                L"出版社：测试出版社\r\n"
                L"出版日期：2020-01\r\n"
                L"ISBN号：978-7-000-00000-0\r\n"
                L"页数：300\r\n"
                L"中图分类号：TP3\r\n"
                L"dxNumber：0000123456\r\n"
                L"URL：https://example.com:8080/book/detail?id=1\r\n"
                L"内容简介：这是一本测试书。\r\n"
                L"内容提要：这是内容提要正文。\r\n";
            auto keys = ParseClipboardBookInfo(clip, d);
            Check(keys.size() == 11, "clipboard: fuzhi 11 fields");
            Check(d.Get(L"书名") == L"测试书名", "clipboard: fuzhi 书名");
            Check(d.Get(L"SS号") == L"12345678", "clipboard: fuzhi ss号->SS号");
            Check(d.Get(L"作者") == L"张三", "clipboard: fuzhi 作者");
            Check(d.Get(L"出版社") == L"测试出版社", "clipboard: fuzhi 出版社");
            Check(d.Get(L"出版日期") == L"2020-01", "clipboard: fuzhi 出版日期");
            Check(d.Get(L"页数") == L"300", "clipboard: fuzhi 页数");
            Check(d.Get(L"中图法分类号") == L"TP3", "clipboard: fuzhi 中图分类号->中图法分类号");
            Check(d.Get(L"DX号") == L"0000123456", "clipboard: fuzhi dxNumber->DX号");
            Check(d.Get(L"ISBN号") == L"978-7-000-00000-0", "clipboard: fuzhi ISBN号 kept as unknown key");
            Check(d.Get(L"URL") == L"https://example.com:8080/book/detail?id=1",
                  "clipboard: fuzhi URL kept, colon in value intact");
            Check(d.Get(L"内容提要") == L"这是内容提要正文。",
                  "clipboard: fuzhi 内容简介+内容提要同进一字段，后行覆盖");
            // xiazai 样例：等号分隔，首行节头，内容提要= 行
            BookInfoData d2;
            std::wstring clip2 =
                L"[General Information]\r\n"
                L"书名=另一本书\r\n"
                L"作者=李四\r\n"
                L"内容提要=简介内容。\r\n"
                L"URL=https://example.com/book/2\r\n";
            auto keys2 = ParseClipboardBookInfo(clip2, d2);
            Check(keys2.size() == 4, "clipboard: xiazai 4 fields, section header skipped");
            Check(d2.Get(L"书名") == L"另一本书", "clipboard: xiazai 书名");
            Check(d2.Get(L"内容提要") == L"简介内容。", "clipboard: xiazai 内容提要=");
            Check(d2.Get(L"URL") == L"https://example.com/book/2", "clipboard: xiazai URL=");
            // 空剪贴板 / 纯垃圾文本 → 0 字段
            BookInfoData d3;
            Check(ParseClipboardBookInfo(L"", d3).empty() && d3.kv.empty(), "clipboard: empty -> 0");
            BookInfoData d4;
            Check(ParseClipboardBookInfo(L"今天天气不错\r\n没有分隔符的行\r\n", d4).empty() && d4.kv.empty(),
                  "clipboard: garbage -> 0");
            // 覆盖语义：剪贴板有的覆盖，没有的保持；半角冒号也认
            BookInfoData d5;
            d5.kv.push_back({L"书名", L"旧名"});
            d5.kv.push_back({L"作者", L"旧作者"});
            auto keys5 = ParseClipboardBookInfo(L"书名:新名\r\n", d5);
            Check(keys5.size() == 1 && d5.Get(L"书名") == L"新名" && d5.Get(L"作者") == L"旧作者",
                  "clipboard: overwrite present only, halfwidth colon");
            // 已知键直通：原书定价
            BookInfoData d6;
            Check(ParseClipboardBookInfo(L"原书定价：39.00\r\n", d6).size() == 1 &&
                      d6.Get(L"原书定价") == L"39.00",
                  "clipboard: known key passthrough 原书定价");
            // 内容提要三种写法各自独立进同一字段：内容提要： / 内容提要= / 摘要：
            {
                BookInfoData a;
                Check(ParseClipboardBookInfo(L"内容提要：提要正文。\r\n", a).size() == 1 &&
                          a.Get(L"内容提要") == L"提要正文。",
                      "clipboard: 内容提要： fuzhi");
                BookInfoData b;
                Check(ParseClipboardBookInfo(L"内容提要=提要正文。\r\n", b).size() == 1 &&
                          b.Get(L"内容提要") == L"提要正文。",
                      "clipboard: 内容提要= xiazai");
                BookInfoData c;
                Check(ParseClipboardBookInfo(L"摘要：摘要正文。\r\n", c).size() == 1 &&
                          c.Get(L"内容提要") == L"摘要正文。",
                      "clipboard: 摘要->内容提要");
            }
            // v3.1.6：内容提要多行值写回前折成单行（BookInfo.dat 每行 键=值，值内禁 CR/LF）
            Check(FlattenBookInfoValue(L"第一行\r\n第二行\n第三行\rd") == L"第一行 第二行 第三行 d",
                  "clipboard: flatten summary newlines");
            {
                BookInfoData d;
                d.kv.push_back({L"书名", L"X"});
                InfoSetKey(d, L"内容提要", FlattenBookInfoValue(L"行一\r\n行二"));
                std::vector<uint8_t> bytes = WriteBookInfo(d);
                std::wstring text = DecodeText(bytes.data(), bytes.size());
                size_t nl = 0;
                for (wchar_t ch : text) if (ch == L'\n') ++nl;
                Check(nl == 3 && text.find(L"内容提要=行一 行二\r\n") != std::wstring::npos,
                      "clipboard: flattened summary writes as one line");
            }
        }
    }

    // ---------- v1.6.3 从网络获取书签：MD5 / kid / a / URL / XML 解析 ----------
    {
        // MD5 RFC 1321 向量
        Check(Md5Hex("") == "d41d8cd98f00b204e9800998ecf8427e", "nettoc: md5 empty");
        Check(Md5Hex("abc") == "900150983cd24fb0d6963f7d28e17f72", "nettoc: md5 abc");
        Check(Md5Hex("message digest") == "f96b697d7cb7938d525a2f31aaf161d0",
              "nettoc: md5 message digest");
        Check(Md5Hex("123456789012345678901234567890123456789012345678901234567890123456"
                     "78901234567890") == "57edf4a22be3c955ac49da2e2107b67a",
              "nettoc: md5 80 digits (two blocks)");

        // a 已知向量（虚构 SS，期望值按协议算法离线算得）
        Check(NetTocA("12345678") == "A543F084C2911FC5F1D232185DEB1C31",
              "nettoc: a known vector 12345678");

        // kid 固定向量（两组固定 K 与填充，逐字节断言）
        const uint8_t filler1[7] = {201, 45, 99, 12, 250, 66, 77};
        Check(NetTocKid("12345678", 0x2A, filler1) == "5B5C5D865E5F60866162C92D630CFA424D2A",
              "nettoc: kid fixed vector 1 byte-exact");
        const uint8_t filler2[7] = {5, 250, 128, 64, 33, 210, 9};
        Check(NetTocKid("12345678", 0x41, filler2) == "7273749D7576779D787905FA804021D20941",
              "nettoc: kid fixed vector 2 byte-exact");
        // kid 现造版：长度/字符集合法，且按「末值作偏移逐项减、去反斜杠」可解回 SS
        {
            std::string kid = NetTocKidRandom("12345678");
            bool shape = kid.size() == 36;
            for (char ch : kid)
                shape = shape && ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F'));
            Check(shape, "nettoc: kid random shape 36 hex");
            auto hexv = [](char ch) -> int {
                if (ch >= '0' && ch <= '9') return ch - '0';
                if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                return -1;
            };
            std::string decoded;
            if (kid.size() == 36) {
                int k = hexv(kid[34]) * 16 + hexv(kid[35]);
                for (int i = 0; i < 10; ++i) {
                    // 字节域算术（格式本体）：(值 - K) mod 256
                    int v = (hexv(kid[i * 2]) * 16 + hexv(kid[i * 2 + 1]) - k) & 0xFF;
                    if (v != '\\') decoded += static_cast<char>(v);
                }
            }
            Check(decoded == "12345678", "nettoc: kid random decodes back to SS");
        }

        // SS 合法性
        Check(NetTocValidSs("12345678"), "nettoc: ss valid");
        Check(!NetTocValidSs(""), "nettoc: ss empty invalid");
        Check(!NetTocValidSs("1503AB43"), "nettoc: ss alpha invalid");
        Check(!NetTocValidSs("1503 543"), "nettoc: ss space invalid");

        // URL 构造
        {
            std::string url = NetTocUrl("12345678", NetTocKid("12345678", 0x2A, filler1));
            Check(url == "http://path.ssreader.com/cat/cat2xml.dll?kid="
                         "5B5C5D865E5F60866162C92D630CFA424D2A&a=A543F084C2911FC5F1D232185DEB1C31",
                  "nettoc: url exact");
        }

        // 样本响应解析：扁平 11 条（虚构书目）
        std::vector<uint8_t> flat(kCatXmlFlat, kCatXmlFlat + kCatXmlFlatLen);
        std::vector<TocEntry> flatEntries;
        Check(NetTocParseXml(flat, flatEntries), "nettoc: parse flat ok");
        Check(flatEntries.size() == 11, "nettoc: flat 11 entries");
        {
            const int wantPages[11] = {1, 9, 18, 27, 36, 45, 54, 63, 72, 80, 87};
            bool pagesOk = flatEntries.size() == 11;
            bool metaOk = pagesOk;
            for (size_t i = 0; i < flatEntries.size() && i < 11; ++i) {
                pagesOk = pagesOk && flatEntries[i].page == wantPages[i];
                metaOk = metaOk && flatEntries[i].depth == 1 && flatEntries[i].field5 == 5;
            }
            Check(pagesOk, "nettoc: flat pages 1/9/18/27/36/45/54/63/72/80/87");
            Check(metaOk, "nettoc: flat depth 1 + field5 5 (PageType 6)");
            Check(flatEntries.size() == 11 &&
                      flatEntries[0].title == L"第1章  认识你的阳台",
                  "nettoc: flat first title (two spaces kept)");
            Check(flatEntries.size() == 11 &&
                      flatEntries[10].title == L"第11章  收获与种子保存",
                  "nettoc: flat last title");
        }

        // 样本响应解析：多级 72 条（虚构书目，15 篇 + 57 节）
        std::vector<uint8_t> multi(kCatXmlMulti, kCatXmlMulti + kCatXmlMultiLen);
        std::vector<TocEntry> multiEntries;
        Check(NetTocParseXml(multi, multiEntries), "nettoc: parse multilevel ok");
        Check(multiEntries.size() == 72, "nettoc: multilevel 72 entries");
        {
            int d1 = 0, d2 = 0;
            for (const TocEntry& e : multiEntries) {
                if (e.depth == 1) ++d1;
                if (e.depth == 2) ++d2;
            }
            Check(d1 == 15 && d2 == 57, "nettoc: multilevel depth counts 15/57");
            Check(multiEntries.size() == 72 &&
                      multiEntries[0].title == L"第一篇 山野的第一封信" &&
                      multiEntries[0].depth == 1 && multiEntries[0].page == 2,
                  "nettoc: multilevel first is tree with own page");
            Check(multiEntries.size() == 72 &&
                      multiEntries[1].title == L"一、出发之前" &&
                      multiEntries[1].depth == 2 && multiEntries[1].page == 2,
                  "nettoc: multilevel child depth 2");
            Check(multiEntries.size() == 72 &&
                      multiEntries[71].title == L"结语 致读者" &&
                      multiEntries[71].depth == 1 && multiEntries[71].page == 643,
                  "nettoc: multilevel last entry");
        }

        // 空 treeview（无此书）与响应分类
        std::vector<uint8_t> emptyBody(kCatXmlEmpty, kCatXmlEmpty + kCatXmlEmptyLen);
        std::vector<TocEntry> tmp;
        Check(NetTocParseXml(emptyBody, tmp) && tmp.empty(), "nettoc: empty treeview parses to 0");
        Check(NetTocParseResponse(200, emptyBody, tmp) == NetTocStatus::EmptyToc,
              "nettoc: classify empty treeview");
        Check(NetTocParseResponse(200, {}, tmp) == NetTocStatus::AuthFail,
              "nettoc: classify 200 + 0 bytes = auth fail");
        Check(NetTocParseResponse(404, flat, tmp) == NetTocStatus::HttpError,
              "nettoc: classify 404");
        {
            std::vector<uint8_t> garbage = {'n', 'o', 't', ' ', 'x', 'm', 'l'};
            Check(NetTocParseResponse(200, garbage, tmp) == NetTocStatus::BadResponse,
                  "nettoc: classify garbage");
        }
        Check(NetTocParseResponse(200, flat, tmp) == NetTocStatus::Ok && tmp.size() == 11,
              "nettoc: classify ok");

        // 合成三级嵌套 + 实体/数字字符引用
        {
            const char* xml =
                "<treeview><tree Caption=\"A &amp; B\" PageNumber=\"3\" PageType=\"6\">"
                "<tree Caption=\"C\" PageNumber=\"4\" PageType=\"6\">"
                "<node Caption=\"&#x4E2D;&#25991;\" PageNumber=\"5\" PageType=\"6\"/>"
                "</tree></tree></treeview>";
            std::vector<uint8_t> body(xml, xml + strlen(xml));
            std::vector<TocEntry> es;
            Check(NetTocParseXml(body, es) && es.size() == 3, "nettoc: synthetic 3 entries");
            Check(es.size() == 3 && es[0].depth == 1 && es[1].depth == 2 && es[2].depth == 3,
                  "nettoc: synthetic depths 1/2/3");
            Check(es.size() == 3 && es[0].title == L"A & B", "nettoc: entity amp unescaped");
            Check(es.size() == 3 && es[2].title == std::wstring(L"\x4E2D\x6587"),
                  "nettoc: numeric character references");
        }

        // 页偏移（预览写回同口径：钳到 ≥0）
        {
            std::vector<TocEntry> es = flatEntries;
            NetTocApplyOffset(es, 3);
            Check(es.size() == 11 && es[0].page == 4 && es[10].page == 90,
                  "nettoc: offset +3");
            NetTocApplyOffset(es, -10);
            Check(es.size() == 11 && es[0].page == 0 && es[1].page == 2,
                  "nettoc: offset negative clamps to 0");
        }

        // 解析结果经 DatCodec 写回再读回一致（写回链完整性）
        {
            std::vector<uint8_t> dat = WriteBookContents(flatEntries);
            BookContentsResult back = ParseBookContents(dat.data(), dat.size());
            Check(back.ok && back.entries.size() == flatEntries.size(),
                  "nettoc: dat roundtrip size");
            bool same = back.entries.size() == flatEntries.size();
            for (size_t i = 0; i < flatEntries.size() && same; ++i)
                same = back.entries[i] == flatEntries[i];
            Check(same, "nettoc: dat roundtrip entries equal");
        }
    }

    // ---------- v1.6.4 体检修复：A1/A2/A3 + C1/C2/C3 ----------
    {
        wchar_t tmpDir[MAX_PATH];
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring root = std::wstring(tmpDir) + L"uvz164\\";
        CreateDirectoryW(root.c_str(), nullptr);

        // A1/C2：OCR 生产端条目 field5 恒 5（PageType 6 的存储值），不再写页码。
        {
            OcrPageResult r;
            r.imgW = 1000;
            r.imgH = 1400;
            OcrLine l;
            l.box = {100, 0, 900, 20};
            l.text = L"第一章 绪论 .... 7";
            l.conf = 0.95f;
            r.lines = {l};
            TocParseOut out = ParseTocFromOcr(r);
            Check(out.entries.size() == 1 && out.entries[0].field5 == 5,
                  "fix164: ocr toc entries carry field5=5, not the page number");
        }
        // A1/C2：预览写回路径——偏移只动 page，field5 原样经 dat 往返。
        {
            std::vector<TocEntry> es = {
                {L"第一章", 1, 10, 5}, {L"附录", 1, 99, 0}, {L"异类", 2, 3, 7}};
            ApplyTocPageOffset(es, 3);
            Check(es[0].page == 13 && es[0].field5 == 5 && es[1].page == 102 &&
                      es[1].field5 == 0 && es[2].page == 6 && es[2].field5 == 7,
                  "fix164: preview offset moves page only, field5 untouched");
            ApplyTocPageOffset(es, -50);
            Check(es[2].page == 0 && es[2].field5 == 7,
                  "fix164: preview offset clamps page at 0, field5 still untouched");
            std::vector<uint8_t> dat = WriteBookContents(es);
            BookContentsResult back = ParseBookContents(dat.data(), dat.size());
            bool same = back.ok && back.entries.size() == es.size();
            for (size_t i = 0; i < es.size() && same; ++i) same = back.entries[i] == es[i];
            Check(same, "fix164: entries survive preview-writeback dat roundtrip incl field5");
        }
        // A2：整本 OCR 汇总行文案——失败如实呈现。
        {
            std::wstring sAll = BuildOcrRunSummary(false, 10, 8, 2, 0, L"", {},
                                                   {L"jsonl", L"txt", L"可搜索 PDF"}, true,
                                                   L"Book_OCR", 0);
            Check(sAll.find(L"全部生成失败") != std::wstring::npos &&
                      sAll.find(L"未生成") != std::wstring::npos,
                  "fix164: all outputs failed summary says so, never plain done");
            std::wstring sPdf = BuildOcrRunSummary(false, 10, 10, 0, 0, L"磁盘已满",
                                                   {L"jsonl", L"txt"}, {L"可搜索 PDF"}, false,
                                                   L"Book_OCR", 0);
            Check(sPdf.find(L"已生成") != std::wstring::npos &&
                      sPdf.find(L"未生成：可搜索 PDF") != std::wstring::npos &&
                      sPdf.find(L"磁盘已满") != std::wstring::npos,
                  "fix164: pdf failure surfaces even with zero failed pages");
            std::wstring sCache = BuildOcrRunSummary(false, 5, 5, 0, 0, L"", {L"txt"}, {},
                                                     false, L"B_OCR", 2);
            Check(sCache.find(L"断点进度保存失败 2 次") != std::wstring::npos,
                  "fix164: cache save failures noted in summary (B4)");
            std::wstring sOk = BuildOcrRunSummary(false, 12, 10, 2, 0, L"", {L"txt"}, {},
                                                  false, L"B_OCR", 0);
            Check(sOk.rfind(L"完成：共 12 页", 0) == 0 &&
                      sOk.find(L"未生成") == std::wstring::npos,
                  "fix164: clean run summary unchanged");
            std::wstring sCancel = BuildOcrRunSummary(true, 3, 3, 0, 0, L"", {}, {}, false,
                                                      L"B_OCR", 0);
            Check(sCancel.rfind(L"已取消", 0) == 0, "fix164: cancel summary unchanged");
        }
        // B1：INI 持久化失败注入——不存在目录必失败；只读 INI 保存失败且旧数据完好。
        {
            std::wstring badIni = root + L"no_such_dir\\x.ini";
            std::vector<BookmarkItem> bms = {{L"D:\\a.uvz", 3, L"书签甲"}};
            Check(!SaveBookmarks(badIni, bms),
                  "fix164: SaveBookmarks to missing dir returns false");
            Check(!SaveSettings(badIni, ReaderSettings{}),
                  "fix164: SaveSettings to missing dir returns false");
            MruList mru;
            mru.Add(L"D:\\a.uvz");
            Check(!SaveMru(badIni, mru), "fix164: SaveMru to missing dir returns false");

            std::wstring ini = root + L"ro.ini";
            std::vector<BookmarkItem> orig = {{L"D:\\a.uvz", 1, L"甲"}, {L"D:\\b.uvz", 2, L"乙"}};
            Check(SaveBookmarks(ini, orig), "fix164: bookmarks save to fresh ini");
            SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_READONLY);
            std::vector<BookmarkItem> other = {{L"D:\\c.uvz", 9, L"丙"}};
            Check(!SaveBookmarks(ini, other),
                  "fix164: SaveBookmarks to read-only ini returns false");
            SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_NORMAL);
            auto backBm = LoadBookmarks(ini);
            Check(backBm.size() == 2 && backBm[0].name == L"甲" && backBm[1].name == L"乙",
                  "fix164: failed save leaves old bookmarks intact");
            DeleteFileW(ini.c_str());
        }
        // B4：断点落盘失败注入——缓存目录路径被普通文件占据。
        {
            std::wstring blocker = root + L"blocker";
            const char one = 'x';
            Check(WriteFileBytes(blocker, reinterpret_cast<const uint8_t*>(&one), 1),
                  "fix164: blocker file created");
            std::wstring cacheDir = blocker + L"\\sub";
            OcrCacheMeta m;
            m.bookPath = L"D:\\a.uvz";
            m.variant = 4;
            m.packVersion = L"1.0";
            m.pageCount = 3;
            Check(!SaveOcrCacheMeta(cacheDir, m),
                  "fix164: cache meta save fails when dir blocked");
            OcrBatchPage pg;
            pg.res.dispPage = 0;
            pg.variant = 4;
            Check(!SaveOcrCachedPage(cacheDir, pg),
                  "fix164: cached page save fails when dir blocked");
        }
        // C3：内容指纹与断点认账。
        {
            std::wstring bookFile = root + L"book1.uvz";
            const char* d1 = "BOOKDATA-1";
            Check(WriteFileBytes(bookFile, reinterpret_cast<const uint8_t*>(d1), 10),
                  "fix164: book file created");
            std::wstring fp1 = ComputeOcrFingerprint(bookFile, "pipeA", 0, L"");
            Check(!fp1.empty() && ComputeOcrFingerprint(bookFile, "pipeA", 0, L"") == fp1,
                  "fix164: fingerprint deterministic");
            Check(ComputeOcrFingerprint(bookFile, "pipeB", 0, L"") != fp1,
                  "fix164: pipe signature change alters fingerprint");
            Check(ComputeOcrFingerprint(bookFile, "pipeA", 1, L"") != fp1,
                  "fix164: rotation change alters fingerprint");
            Check(ComputeOcrFingerprint(bookFile, "pipeA", 0, L"0,0,100,50") != fp1,
                  "fix164: ignore rects change alters fingerprint");
            const char* d2 = "BOOKDATA-2-LONGER";
            Check(WriteFileBytes(bookFile, reinterpret_cast<const uint8_t*>(d2), 17),
                  "fix164: book file replaced at same path");
            std::wstring fp2 = ComputeOcrFingerprint(bookFile, "pipeA", 0, L"");
            Check(fp2 != fp1, "fix164: same-path different book alters fingerprint");

            std::wstring cd = root + L"cache2";
            OcrCacheMeta m2;
            m2.bookPath = bookFile;
            m2.variant = 4;
            m2.packVersion = L"1.0";
            m2.pageCount = 9;
            m2.fingerprint = fp2;
            Check(SaveOcrCacheMeta(cd, m2), "fix164: v2 meta saves");
            OcrCacheMeta back2;
            Check(LoadOcrCacheMeta(cd, back2) && back2.metaVersion == 2 &&
                      back2.fingerprint == fp2,
                  "fix164: v2 meta round-trips with fingerprint");
            OcrCacheMeta want = m2;
            Check(OcrCacheMetaMatches(back2, want), "fix164: matching fingerprint accepted");
            want.fingerprint = fp1;
            Check(!OcrCacheMetaMatches(back2, want),
                  "fix164: stale fingerprint rejected after book swap");

            std::wstring cd1 = root + L"cache1";
            CreateDirectoryW(cd1.c_str(), nullptr);
            std::string v1 = "book=x\nvariant=4\nversion=1.0\npages=9\n";
            Check(WriteFileBytes(cd1 + L"\\meta.txt",
                                 reinterpret_cast<const uint8_t*>(v1.data()), v1.size()),
                  "fix164: legacy meta written");
            OcrCacheMeta back1;
            Check(LoadOcrCacheMeta(cd1, back1) && back1.metaVersion == 1 &&
                      back1.fingerprint.empty(),
                  "fix164: legacy meta loads as v1 without fingerprint");
            OcrCacheMeta want1;
            want1.variant = 4;
            want1.packVersion = L"1.0";
            want1.pageCount = 9;
            want1.fingerprint = fp2;
            Check(!OcrCacheMetaMatches(back1, want1),
                  "fix164: legacy checkpoint never resumed");
        }
        // A3：书标签提示文案长度恒有界。
        {
            std::wstring tip = BuildTabTooltip(std::wstring(500, L'书'),
                                               std::wstring(600, L'p'));
            Check(tip.size() <= 604 && tip.find(L'…') != std::wstring::npos,
                  "fix164: tab tooltip bounded with truncation marks");
            Check(BuildTabTooltip(L"短题", L"D:\\a.uvz") == L"短题\r\nD:\\a.uvz",
                  "fix164: short tab tooltip unchanged");
        }
    }

    // ---------- 文件关联：ProgID 注册 / 备份 / 恢复（HKCU，测完原样恢复） ----------
    {
        auto readUv = []() -> std::wstring {
            wchar_t buf[512];
            DWORD cb = sizeof(buf);
            if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Classes\\.uvz", nullptr,
                             RRF_RT_REG_SZ, nullptr, buf, &cb) != ERROR_SUCCESS || cb == 0)
                return std::wstring();
            size_t len = cb / sizeof(wchar_t);
            if (len > 0 && buf[len - 1] == L'\0') --len;
            return std::wstring(buf, len);
        };
        auto readStr = [](const wchar_t* sub, const wchar_t* name) -> std::wstring {
            wchar_t buf[1024];
            DWORD cb = sizeof(buf);
            if (RegGetValueW(HKEY_CURRENT_USER, sub, name, RRF_RT_REG_SZ, nullptr, buf,
                             &cb) != ERROR_SUCCESS ||
                cb == 0)
                return std::wstring();
            size_t len = cb / sizeof(wchar_t);
            if (len > 0 && buf[len - 1] == L'\0') --len;
            return std::wstring(buf, len);
        };
        std::wstring before = readUv();
        if (before == std::wstring(kFileAssocProgId)) {
            // 上次测试残留：先清掉，回到干净状态再测。
            std::wstring e0;
            SetFileAssocEnabled(false, e0);
            before = readUv();
        }
        std::wstring err;
        Check(SetFileAssocEnabled(true, err), "fileassoc: enable ok");
        Check(FileAssocEnabled(), "fileassoc: enabled after enable");
        Check(readUv() == std::wstring(kFileAssocProgId),
              "fileassoc: .uvz points to FolioZ.uvz");
        Check(readStr(L"Software\\Classes\\FolioZ.uvz", nullptr) == L"FolioZ UVZ 图书",
              "fileassoc: ProgID display name");
        std::wstring icon = readStr(L"Software\\Classes\\FolioZ.uvz\\DefaultIcon", nullptr);
        Check(!icon.empty() && icon.size() > 2 && icon.compare(icon.size() - 2, 2, L",0") == 0,
              "fileassoc: DefaultIcon ends with ,0");
        std::wstring cmd =
            readStr(L"Software\\Classes\\FolioZ.uvz\\shell\\open\\command", nullptr);
        Check(cmd.find(L"\"%1\"") != std::wstring::npos,
              "fileassoc: open command passes %1");
        if (!before.empty())
            Check(readStr(L"Software\\Classes\\FolioZ.uvz", L"PrevDefault") == before,
                  "fileassoc: previous ProgID backed up");
        Check(SetFileAssocEnabled(false, err), "fileassoc: disable ok");
        Check(!FileAssocEnabled(), "fileassoc: disabled after disable");
        Check(readStr(L"Software\\Classes\\FolioZ.uvz", nullptr).empty(),
              "fileassoc: ProgID tree removed");
        Check(readUv() == before, "fileassoc: .uvz restored to previous value");
    }

    std::printf("TOTAL pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
