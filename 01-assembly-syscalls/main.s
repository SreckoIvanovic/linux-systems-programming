global _start

extern dprintf

%define SYS_EXIT    1
%define SYS_OPEN    5
%define SYS_CLOSE   6
%define SYS_CHDIR   12
%define SYS_TIME    13
%define SYS_CHMOD   15
%define SYS_SYNC    36
%define SYS_MKDIR   39

%define O_WRONLY    1
%define O_CREAT     64
%define O_TRUNC     512

%define DIR_MODE    0755o
%define FILE_MODE   0640o
%define SECS_DAY    86400
%define SECS_HOUR   3600
%define SECS_MIN    60

section .data
    dir_name  db 'portfolio_demo', 0
    file_name db 'runtime.dat', 0
    fmt_time  db '%02d-%02d-%02d', 0

section .bss
    fd      resd 1
    hours   resd 1
    minutes resd 1
    seconds resd 1

section .text

_start:
    mov eax, SYS_MKDIR
    mov ebx, dir_name
    mov ecx, DIR_MODE
    int 0x80

    call sync_filesystem

    mov eax, SYS_CHDIR
    mov ebx, dir_name
    int 0x80
    cmp eax, 0
    jl exit_error

    mov eax, SYS_OPEN
    mov ebx, file_name
    mov ecx, O_WRONLY | O_CREAT | O_TRUNC
    mov edx, FILE_MODE
    int 0x80
    cmp eax, 0
    jl exit_error
    mov [fd], eax

    mov eax, SYS_CHMOD
    mov ebx, file_name
    mov ecx, FILE_MODE
    int 0x80
    cmp eax, 0
    jl close_and_error

    mov eax, SYS_TIME
    xor ebx, ebx
    int 0x80
    cmp eax, 0
    jl close_and_error

    xor edx, edx
    mov ebx, SECS_DAY
    div ebx

    mov eax, edx
    xor edx, edx
    mov ebx, SECS_HOUR
    div ebx
    mov [hours], eax

    mov eax, edx
    xor edx, edx
    mov ebx, SECS_MIN
    div ebx
    mov [minutes], eax
    mov [seconds], edx

    push dword [seconds]
    push dword [minutes]
    push dword [hours]
    push fmt_time
    push dword [fd]
    call dprintf
    add esp, 20
    cmp eax, 0
    jl close_and_error

    mov eax, SYS_CLOSE
    mov ebx, [fd]
    int 0x80

    call sync_filesystem

    mov eax, SYS_EXIT
    xor ebx, ebx
    int 0x80

close_and_error:
    mov eax, SYS_CLOSE
    mov ebx, [fd]
    int 0x80

exit_error:
    mov eax, SYS_EXIT
    mov ebx, 1
    int 0x80

sync_filesystem:
    mov eax, SYS_SYNC
    int 0x80
    ret
