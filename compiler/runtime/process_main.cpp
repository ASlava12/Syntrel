#include "process_runner.hpp"

int main(int argc,char** argv) {
    return lang::process_host::run_process(new_lang_process_info,new_lang_process_entry,argc-1,argv+1);
}
