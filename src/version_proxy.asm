; 64-bit MASM proxy jump table for Windows System32 version.dll
; Preserves all registers, stack arguments, and floating-point registers 100% transparently.

.data
EXTERN g_Orig_GetFileVersionInfoA:QWORD
EXTERN g_Orig_GetFileVersionInfoByHandle:QWORD
EXTERN g_Orig_GetFileVersionInfoExA:QWORD
EXTERN g_Orig_GetFileVersionInfoExW:QWORD
EXTERN g_Orig_GetFileVersionInfoSizeA:QWORD
EXTERN g_Orig_GetFileVersionInfoSizeExA:QWORD
EXTERN g_Orig_GetFileVersionInfoSizeExW:QWORD
EXTERN g_Orig_GetFileVersionInfoSizeW:QWORD
EXTERN g_Orig_GetFileVersionInfoW:QWORD
EXTERN g_Orig_VerFindFileA:QWORD
EXTERN g_Orig_VerFindFileW:QWORD
EXTERN g_Orig_VerInstallFileA:QWORD
EXTERN g_Orig_VerInstallFileW:QWORD
EXTERN g_Orig_VerLanguageNameA:QWORD
EXTERN g_Orig_VerLanguageNameW:QWORD
EXTERN g_Orig_VerQueryValueA:QWORD
EXTERN g_Orig_VerQueryValueW:QWORD

.code

Proxy_GetFileVersionInfoA PROC
    jmp qword ptr [g_Orig_GetFileVersionInfoA]
Proxy_GetFileVersionInfoA ENDP

Proxy_GetFileVersionInfoByHandle PROC
    jmp qword ptr [g_Orig_GetFileVersionInfoByHandle]
Proxy_GetFileVersionInfoByHandle ENDP

Proxy_GetFileVersionInfoExA PROC
    jmp qword ptr [g_Orig_GetFileVersionInfoExA]
Proxy_GetFileVersionInfoExA ENDP

Proxy_GetFileVersionInfoExW PROC
    jmp qword ptr [g_Orig_GetFileVersionInfoExW]
Proxy_GetFileVersionInfoExW ENDP

Proxy_GetFileVersionInfoSizeA PROC
    jmp qword ptr [g_Orig_GetFileVersionInfoSizeA]
Proxy_GetFileVersionInfoSizeA ENDP

Proxy_GetFileVersionInfoSizeExA PROC
    jmp qword ptr [g_Orig_GetFileVersionInfoSizeExA]
Proxy_GetFileVersionInfoSizeExA ENDP

Proxy_GetFileVersionInfoSizeExW PROC
    jmp qword ptr [g_Orig_GetFileVersionInfoSizeExW]
Proxy_GetFileVersionInfoSizeExW ENDP

Proxy_GetFileVersionInfoSizeW PROC
    jmp qword ptr [g_Orig_GetFileVersionInfoSizeW]
Proxy_GetFileVersionInfoSizeW ENDP

Proxy_GetFileVersionInfoW PROC
    jmp qword ptr [g_Orig_GetFileVersionInfoW]
Proxy_GetFileVersionInfoW ENDP

Proxy_VerFindFileA PROC
    jmp qword ptr [g_Orig_VerFindFileA]
Proxy_VerFindFileA ENDP

Proxy_VerFindFileW PROC
    jmp qword ptr [g_Orig_VerFindFileW]
Proxy_VerFindFileW ENDP

Proxy_VerInstallFileA PROC
    jmp qword ptr [g_Orig_VerInstallFileA]
Proxy_VerInstallFileA ENDP

Proxy_VerInstallFileW PROC
    jmp qword ptr [g_Orig_VerInstallFileW]
Proxy_VerInstallFileW ENDP

Proxy_VerLanguageNameA PROC
    jmp qword ptr [g_Orig_VerLanguageNameA]
Proxy_VerLanguageNameA ENDP

Proxy_VerLanguageNameW PROC
    jmp qword ptr [g_Orig_VerLanguageNameW]
Proxy_VerLanguageNameW ENDP

Proxy_VerQueryValueA PROC
    jmp qword ptr [g_Orig_VerQueryValueA]
Proxy_VerQueryValueA ENDP

Proxy_VerQueryValueW PROC
    jmp qword ptr [g_Orig_VerQueryValueW]
Proxy_VerQueryValueW ENDP

END
