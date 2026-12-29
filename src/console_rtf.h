#pragma once
#include "console_buffer.h"
#include <richedit.h>
#include <charconv>

namespace console::detail {
// RichEdit retains native Unicode selection, wrapping, scrolling and zoom.
// Stream a page in one transaction instead of reformatting after each run.
// Only fixed controls enter the RTF grammar. Engine text is always escaped.
struct RichPage {
    std::string body;
    std::vector<COLORREF> palette{ink,muted,error,warn,mint,good};
    int current=-1;

    void number(int n) {
        char digits[16];
        auto end=std::to_chars(digits,digits+sizeof(digits),n).ptr;
        body.append(digits,end);
    }
    void color(COLORREF c) {
        auto pos=std::find(palette.begin(),palette.end(),c);
        auto i=int(pos-palette.begin());
        if (pos==palette.end()) {
            if (i>=64) i=0;
            else palette.push_back(c);
        }
        if (current==i) return;
        current=i;
        body+="\\cf";
        number(i+1);
        body+=' ';
    }
    void append(Span value,COLORREF c) {
        color(c);
        for (wchar_t ch:value) {
            if (ch==L'\t') body+="\\tab ";
            else if (ch>=32 && ch<127) {
                if (ch==L'\\' || ch==L'{' || ch==L'}') body+='\\';
                body+=char(ch);
            } else {
                body+="\\u";
                number(int16_t(ch));
                body+=' ';
            }
        }
    }
    void row(const Line& line,const Row& row) {
        append(clockText(line.time),muted);
        body+="  ";
        if (row.start) append(L"↳ ",muted);
        size_t end=row.start+row.length;
        for (size_t i=0;i<line.runs.size() && line.runs[i].start<end;++i) {
            size_t start=std::max(row.start,line.runs[i].start);
            size_t last=i+1==line.runs.size()?end:std::min(end,line.runs[i+1].start);
            if (last<=start) continue;
            COLORREF tint=line.kind==Errors?error:line.kind==Warnings?warn:line.runs[i].color;
            append(Span(line.text).substr(start,last-start),tint);
        }
        if (row.count>1) {
            append(L"   ×",mint);
            number(int(row.count));
        }
    }
    void apply(HWND target,int points2,bool append=false) {
        std::string page;
        body.swap(page);
        body="{\\rtf1\\ansi\\deff0\\uc0{\\fonttbl{\\f0\\fmodern Consolas;}}{\\colortbl;";
        for (auto c:palette) {
            body+="\\red";number(GetRValue(c));
            body+="\\green";number(GetGValue(c));
            body+="\\blue";number(GetBValue(c));
            body+=';';
        }
        body+="}\\f0\\fs";number(points2);
        body+=' ';
        body+=page;
        body+='}';
        std::string_view data=body;
        EDITSTREAM stream{};
        stream.dwCookie=DWORD_PTR(&data);
        stream.pfnCallback=[](DWORD_PTR cookie,LPBYTE out,LONG len,LONG* n)->DWORD {
            auto& s=*reinterpret_cast<std::string_view*>(cookie);
            *n=LONG(std::min(s.size(),size_t(len)));
            memcpy(out,s.data(),*n);
            s.remove_prefix(*n);
            return 0;
        };
        if (append) SendMessageW(target,EM_SETSEL,-1,-1);
        SendMessageW(target,EM_STREAMIN,SF_RTF|(append?SFF_SELECTION:0),LPARAM(&stream));
    }
};
} // namespace console::detail
