#pragma once
#include "ui_theme.h"
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

// All log state except the ingress queue belongs to the window thread.
// The engine observer only copies pieces. Color calls can split a word,
// a line can span several timer ticks and one piece can contain many lines.
namespace console::detail {
using Text=std::wstring;
using Span=std::wstring_view;
constexpr COLORREF base=ui::rgb(ui::bg), panel=ui::rgb(ui::panel), ink=ui::rgb(ui::text),
    muted=ui::rgb(ui::muted), mint=ui::rgb(ui::accent), error=ui::rgb(ui::error),
    warn=ui::rgb(ui::warn), good=ui::rgb(ui::good);
constexpr size_t limit=1'500'000, maxLines=10000, maxPending=12000;

inline Text wide(const char* p) {
    if (!p || !*p) return {};
    int n=MultiByteToWideChar(CP_UTF8,0,p,-1,nullptr,0);
    if (!n) return {};
    Text t(n,0);
    MultiByteToWideChar(CP_UTF8,0,p,-1,t.data(),n);
    t.pop_back();
    return t;
}
inline std::string utf8(Span t) {
    int n=WideCharToMultiByte(CP_UTF8,0,t.data(),int(t.size()),nullptr,0,nullptr,nullptr);
    std::string s(n,0);
    if (n) WideCharToMultiByte(CP_UTF8,0,t.data(),int(t.size()),s.data(),n,nullptr,nullptr);
    return s;
}
inline Text lower(Text t) {
    if (std::any_of(t.begin(),t.end(),[](wchar_t c){return c>127;})) {
        CharLowerBuffW(t.data(),DWORD(t.size()));
    } else {
        for (wchar_t& c:t) if (c>=L'A' && c<=L'Z') c+=L'a'-L'A';
    }
    return t;
}
inline uint64_t clockStamp() {
    FILETIME f;
    GetSystemTimeAsFileTime(&f);
    return (uint64_t(f.dwHighDateTime)<<32)|f.dwLowDateTime;
}
inline Text clockText(uint64_t stamp) {
    // Cache only the current second, not the timezone offset across DST.
    thread_local uint64_t previous=0;
    thread_local Text formatted;
    if (uint64_t second=stamp/10000000; second!=previous || formatted.empty()) {
        previous=second;
        FILETIME f{DWORD(stamp),DWORD(stamp>>32)}, local{};
        SYSTEMTIME t{};
        FileTimeToLocalFileTime(&f,&local);
        FileTimeToSystemTime(&local,&t);
        wchar_t buf[16]{};
        swprintf(buf,std::size(buf),L"%02u:%02u:%02u",t.wHour,t.wMinute,t.wSecond);
        formatted=buf;
    }
    return formatted;
}
struct Part {
    Text text;
    COLORREF color;
    uint64_t time=clockStamp();
    bool local=false;
};
struct ColorRun {
    size_t start;
    COLORREF color;
    bool operator==(const ColorRun&) const=default;
};
enum Category { All, Errors, Warnings, Lua, Turbo };
struct Line {
    Text text,key;
    std::vector<ColorRun> runs;
    uint64_t time{},id{};
    Category kind=All;
    bool lua=false,turbo=false,local=false;
    void append(Span s,const Part& p) {
        if (s.empty()) return;
        if (runs.empty() || runs.back().color!=p.color) runs.push_back({text.size(),p.color});
        text.append(s);
    }
    void classify() {
        key=lower(text);
        auto has=[&](Span s) {return key.find(s)!=Text::npos;};
        lua=has(L"lua");
        turbo=local || key.starts_with(L"[turbo]") || has(L"[gmod turbo") || key.starts_with(L"[combatprof");
        // Our own status can say "Errors: 0". Engine output still gets classified.
        if (local) return;
        if (has(L"error") || has(L"ошиб") || has(L"failed") || has(L"unknown command") ||
            has(L"cannot load") || has(L"exception") || has(L"fatal") || has(L"не удалось") || has(L"attempt to ") ||
            (!runs.empty() && runs[0].color==error)) kind=Errors;
        else if (has(L"warn") || has(L"missing") || has(L"предупрежд") ||
                 (!runs.empty() && runs[0].color==warn)) kind=Warnings;
        else kind=All;
    }
    bool matches(int filter,const Text& term) const {
        return (!filter || filter==kind || (filter==Lua && lua) || (filter==Turbo && turbo))
            && (term.empty() || key.find(term)!=Text::npos);
    }
};
struct Buffer {
    std::deque<Line> lines;
    Line tail;
    uint64_t nextId=1, expired=0, lostPieces=0;
    size_t units=0, errors=0, warnings=0;

    void commit() {
        tail.classify();
        units+=tail.text.size()+1;
        errors+=tail.kind==Errors;
        warnings+=tail.kind==Warnings;
        lines.emplace_back(std::move(tail));
        tail={};
        trim();
    }
    void trim() {
        while (size()>maxLines || units+tail.text.size()>limit) {
            const auto& l=lines.front();
            units-=l.text.size()+1;
            errors-=l.kind==Errors;
            warnings-=l.kind==Warnings;
            lines.pop_front();
            ++expired;
        }
    }
    void ingest(const Part& p) {
        if (p.local && !tail.text.empty()) commit();
        const Span piece=p.text;
        for (size_t i=0;i<piece.size();) {
            if (!tail.time) { tail.time=p.time; tail.id=nextId++; tail.local=p.local; }
            auto j=piece.find_first_of(L"\r\n",i);
            if (j==Span::npos) j=piece.size();
            auto n=std::min(j-i,limit-1-tail.text.size());
            if (n<j-i && n && IS_HIGH_SURROGATE(piece[i+n-1])) --n;
            tail.append(piece.substr(i,n),p);
            i+=n;
            if (i<j) { commit(); continue; }
            if (j==piece.size()) break;
            if (piece[j]==L'\n') commit();
            ++i;
        }
    }
    void append(std::deque<Part>& pieces,size_t incomingUnits) {
        auto first=pieces.begin();
        // A single print can contain more records than our entire history.
        // Skip only the prefix which would be evicted within this very batch.
        if (incomingUnits>maxLines) {
            size_t linesIn=0;
            for (const auto& p:pieces) linesIn+=std::count(p.text.begin(),p.text.end(),L'\n');
            if (linesIn>maxLines) {
                expired+=linesIn-maxLines;
                tail={};
                first=pieces.end();
                size_t remaining=maxLines;
                while (first!=pieces.begin()) {
                    auto& s=(--first)->text;
                    size_t n=std::count(s.begin(),s.end(),L'\n');
                    if (n<=remaining) {remaining-=n;continue;}
                    size_t cut=s.size();
                    for (size_t i=0;i<=remaining;++i) cut=s.rfind(L'\n',cut-1);
                    s.erase(0,cut+1);
                    break;
                }
            }
        }
        for (;first!=pieces.end();++first) ingest(*first);
        if (!tail.text.empty()) {tail.classify();trim();}
    }
    size_t size() const {return lines.size()+!tail.text.empty();}
    const Line& at(size_t i) const {return i<lines.size()?lines[i]:tail;}
    uint64_t errorCount() const {return errors+(tail.kind==Errors);}
    uint64_t warningCount() const {return warnings+(tail.kind==Warnings);}
};

// Consecutive duplicates are a view property. Raw records and timestamps stay
// intact for ungrouping/export. A giant line gets navigable slices, never a
// truncated preview. Page anchors survive eviction at the front of the deque.
struct Row {
    size_t line,start,length,count;
};
struct Anchor {
    uint64_t id;
    size_t start;
    auto operator<=>(const Anchor&) const=default;
};
struct Projection {
    static constexpr size_t slice=4096, pageRows=56, pageChars=8192;
    std::vector<Row> rows;
    size_t first=0,last=0;
    Anchor low{},high{};
    size_t hits=0;
    void rebuild(const Buffer& buffer,int filter,const Text& term,bool group) {
        rows.clear();
        hits=0;
        for (size_t i=0;i<buffer.size();++i) {
            const auto& line=buffer.at(i);
            if (!line.matches(filter,term)) continue;
            ++hits;
            if (group && !rows.empty() && line.text.size()<=slice) {
                auto& r=rows.back();
                if (r.line+r.count==i && line.text==buffer.at(r.line).text &&
                    line.local==buffer.at(r.line).local && line.runs==buffer.at(r.line).runs) {
                    ++r.count;
                    continue;
                }
            }
            size_t start=0;
            do {
                size_t n=std::min(slice,line.text.size()-start);
                if (start+n<line.text.size() && IS_HIGH_SURROGATE(line.text[start+n-1])) --n;
                rows.push_back({i,start,n,1});
                start+=n;
            } while (start<line.text.size());
        }
    }
    Anchor anchor(const Buffer& b,const Row& row) const {return {b.at(row.line).id,row.start};}
    enum Jump { Latest, Oldest, Earlier, Later };
    void page(const Buffer& b,Jump jump) {
        first=0;
        last=rows.size();
        if (!last) { low=high={}; return; }
        if (jump==Earlier) {
            last=size_t(std::lower_bound(rows.begin(),rows.end(),low,
                [&](const Row& r,Anchor a){return anchor(b,r)<a;})-rows.begin());
            if (!last) {jump=Oldest;last=rows.size();}
        }
        if (jump==Later) {
            first=size_t(std::upper_bound(rows.begin(),rows.end(),high,
                [&](Anchor a,const Row& r){return a<anchor(b,r);})-rows.begin());
            if (first==last) {jump=Latest;first=0;}
        }
        size_t budget=pageChars;
        if (jump==Latest || jump==Earlier) {
            first=last;
            while (first && last-first<pageRows && rows[first-1].length<=budget)
                budget-=rows[--first].length;
        } else {
            last=first;
            while (last<rows.size() && last-first<pageRows && rows[last].length<=budget)
                budget-=rows[last++].length;
        }
        low=anchor(b,rows[first]);
        high=anchor(b,rows[last-1]);
    }
};
} // namespace console::detail
