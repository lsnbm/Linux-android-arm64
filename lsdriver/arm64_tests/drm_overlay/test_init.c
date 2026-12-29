#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <unistd.h>

// 满足 ARM64 Bionic static executable 的 TLS 对齐要求。
__asm__(".pushsection .tdata,\"awT\",%progbits\n"
        ".balign 64\n"
        ".byte 0\n"
        ".popsection\n");

int main(void)
{
    int console = open("/dev/console", O_RDWR);
    if (console >= 0)
    {
        dup2(console, STDIN_FILENO);
        dup2(console, STDOUT_FILENO);
        dup2(console, STDERR_FILENO);
        if (console > STDERR_FILENO) close(console);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("DRM_OVERLAY_GUEST_BEGIN");
    int status = 1;
    if (mount("proc", "/proc", "proc", 0, NULL) < 0)
        fprintf(stderr, "DRM_OVERLAY_GUEST_FAIL mount errno=%d\n", errno);
    else
    {
        int descriptor = open("/drm_overlay_test.ko", O_RDONLY | O_CLOEXEC);
        if (descriptor < 0) fprintf(stderr, "DRM_OVERLAY_GUEST_FAIL open errno=%d\n", errno);
        else
        {
            int result = syscall(SYS_finit_module, descriptor, "", 0);
            int error = errno;
            close(descriptor);
            if (result) fprintf(stderr, "DRM_OVERLAY_GUEST_FAIL load errno=%d\n", error);
            else if (syscall(SYS_delete_module, "drm_overlay_test", 0))
                fprintf(stderr, "DRM_OVERLAY_GUEST_FAIL unload errno=%d\n", errno);
            else
            {
                puts("DRM_OVERLAY_GUEST_PASS loaded=1 unloaded=1");
                status = 0;
            }
        }
    }
    sync();
    syscall(SYS_reboot, 0xfee1dead, 0x28121969, 0x4321fedc, NULL);
    return status;
}