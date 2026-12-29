#pragma once

#include <sys/utsname.h>


error_t
local_hostname_net(blob_t * hostname)
{
    struct utsname uts;
    if (uname(&uts)) {
        return -1;
    }

    add_cstr_blob(hostname, uts.nodename);
    blob_t * suffix = stk_blob(256);
    add_cstr_blob(suffix, ".local");

    if (!ends_with_blob(hostname, suffix)) {
        add_blob(hostname, suffix);
    }

    return 0;
}

