#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

int main(void) {
    WSADATA sockets;
    BOOL working_set = SetProcessWorkingSetSize(GetCurrentProcess(), 0x80000000u, 0xc0000000u);
    DWORD windows_error = working_set ? 0 : GetLastError();
    int winsock_error = WSAStartup(MAKEWORD(2, 2), &sockets);
    if (winsock_error == 0) WSACleanup();
    printf("working_set=%d win32_error=%lu winsock_error=%d\n", working_set, (unsigned long)windows_error, winsock_error);
    return 0;
}
