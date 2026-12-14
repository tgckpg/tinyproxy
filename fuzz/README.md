macos

Fuzz for 8 hours
```
caffeinate make -C fuzz run-file_conf \
    LIBEVENT_SRC=libevent2/ \
    MAX_TOTAL_TIME=28800 \
    MAX_LEN=65536 \
    CC="$(brew --prefix llvm)/bin/clang"
```

Fuzz incoming TCP PROXY protocol v2 headers (including IPv6, LOCAL,
truncated frames, and trailing application bytes):

```
caffeinate make -C fuzz run-proxy_v2_parse \
    MAX_TOTAL_TIME=28800 \
    MAX_LEN=65551 \
    CC="$(brew --prefix llvm)/bin/clang"
```

This target compiles without libevent. The larger MAX_LEN covers the
maximum 16-byte fixed header plus 65535 bytes of address/TLV data.
