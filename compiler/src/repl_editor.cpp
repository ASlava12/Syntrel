#include "repl_editor.hpp"
#ifdef LANG_LIBEDIT
#include <algorithm>
#include <clocale>
#include <cstdio>
#include <histedit.h>
#endif

namespace lang {
struct ReplEditor::Impl {
#ifdef LANG_LIBEDIT
    EditLine* editor{};
    History* history_list{};
    HistEvent event{};
    const char* prompt{};
    Complete complete;

    static Impl& self(EditLine* el) {
        void* context=nullptr;
        el_get(el,EL_CLIENTDATA,&context);
        return *static_cast<Impl*>(context);
    }
    static const char* get_prompt(EditLine* el) { return self(el).prompt; }
    static unsigned char tab(EditLine* el,int) noexcept {
        try {
            auto* line=el_line(el);
            std::string_view before(line->buffer,line->cursor-line->buffer);
            if (line->cursor!=line->lastchar && std::string_view("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_").find(*line->cursor)!=std::string_view::npos)
                return CC_ERROR;
            if (before.find_first_not_of(' ')==before.npos)
                return el_insertstr(el,std::string(4-before.size()%4,' ').c_str())<0?CC_ERROR:CC_REFRESH;
            auto [prefix,names]=self(el).complete(before);
            if (names.empty()) return CC_ERROR;
            // Sorted endpoints have exactly the common prefix of the set.
            auto last=std::mismatch(names.front().begin(),names.front().end(),
                                    names.back().begin(),names.back().end()).first;
            auto length=static_cast<std::size_t>(last-names.front().begin());
            if (length>prefix.size()) {
                auto suffix=names.front().substr(prefix.size(),length-prefix.size());
                return el_insertstr(el,suffix.c_str())<0?CC_ERROR:CC_REFRESH;
            }
            if (names.size()==1) return CC_REFRESH;
            std::fputc('\n',stdout);
            for (std::size_t i=0;i<names.size();++i) {
                if (i==48) {std::fputs("...",stdout);break;}
                std::printf("%s  ",names[i].c_str());
            }
            std::fputc('\n',stdout);
            std::fflush(stdout);
            return CC_REDISPLAY;
        } catch (...) { return CC_ERROR; } // never unwind through the C editor
    }
    ~Impl() {
        if (editor) el_end(editor);
        if (history_list) history_end(history_list);
    }
#endif
};
ReplEditor::ReplEditor(bool interactive,Complete complete) {
#ifdef LANG_LIBEDIT
    if (!interactive) return;
    std::setlocale(LC_CTYPE,"");
    auto state=std::make_unique<Impl>();
    state->complete=std::move(complete);
    auto el=state->editor=el_init("new-lang",stdin,stdout,stderr);
    if (!el || el_set(el,EL_CLIENTDATA,state.get())<0 ||
        el_set(el,EL_PROMPT,Impl::get_prompt)<0 || el_set(el,EL_EDITOR,"emacs")<0 ||
        el_set(el,EL_SIGNAL,1)<0 ||
        el_set(el,EL_ADDFN,"lang-complete","Complete a language identifier",Impl::tab)<0 ||
        el_set(el,EL_BIND,"^I","lang-complete",static_cast<const char*>(nullptr))<0) return;
    if (auto* list=state->history_list=history_init()) {
        history(list,&state->event,H_SETSIZE,256);
        history(list,&state->event,H_SETUNIQUE,1);
        el_set(el,EL_HIST,history,list);
        for (auto sequence:{"^[[A","^[OA"})
            el_set(el,EL_BIND,sequence,"ed-prev-history",static_cast<const char*>(nullptr));
        for (auto sequence:{"^[[B","^[OB"})
            el_set(el,EL_BIND,sequence,"ed-next-history",static_cast<const char*>(nullptr));
    }
    impl_=std::move(state);
#else
    (void)interactive;(void)complete;
#endif
}
ReplEditor::~ReplEditor()=default;
bool ReplEditor::enabled() const { return bool(impl_); }
std::string ReplEditor::read(const char* prompt) {
#ifdef LANG_LIBEDIT
    impl_->prompt=prompt;
    int count=0;
    auto* text=el_gets(impl_->editor,&count);
    if (text && count>0) {
        std::string line(text,static_cast<std::size_t>(count));
        if (impl_->history_list && line.size()<=16*1024 && line.find_first_not_of(" \t\r\n")!=line.npos)
            history(impl_->history_list,&impl_->event,H_ENTER,line.c_str());
        return line;
    }
#else
    (void)prompt;
#endif
    return {};
}
}
