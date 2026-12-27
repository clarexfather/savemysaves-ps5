#include <dlfcn.h>
#include <stdio.h>

int sceAppInstUtilInitialize(void);

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int err = sceAppInstUtilInitialize();
    printf("init = 0x%x\n", err);

    const char *syms[] = {
        "sceAppInstUtilAppInstallTitleDir",
        "sceAppInstUtilAppInstallAll",
        "sceAppInstUtilAppInstallMediaPlayer",
        "sceAppInstUtilAppInstallPkg",
        "sceAppInstUtilInstallByPackage",
        NULL
    };
    for (int i = 0; syms[i]; i++) {
        void *p = dlsym(RTLD_DEFAULT, syms[i]);
        printf("  %s -> %p\n", syms[i], p);
    }

    int (*fn_all)(void *) = (int (*)(void *))dlsym(RTLD_DEFAULT, "sceAppInstUtilAppInstallAll");
    if (fn_all) {
        int r = fn_all(0);
        printf("sceAppInstUtilAppInstallAll(0) = 0x%x\n", r);
    }
    return 0;
}
