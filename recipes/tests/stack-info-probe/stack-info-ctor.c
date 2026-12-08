#include <errno.h>
#include <sys/auxv.h>

static unsigned long ctor_pagesz = 0;
static int ctor_pagesz_errno = 0;
static unsigned long ctor_secure = 0;
static int ctor_secure_errno = 0;
static int ctor_ran = 0;

__attribute__((constructor)) static void stack_info_ctor_init(void) {
    errno = 0;
    ctor_pagesz = getauxval(AT_PAGESZ);
    ctor_pagesz_errno = errno;
    errno = 0;
    ctor_secure = getauxval(AT_SECURE);
    ctor_secure_errno = errno;
    ctor_ran = 1;
}

void stack_info_ctor_get(
    int *ran,
    unsigned long *pagesz,
    int *pagesz_err,
    unsigned long *secure,
    int *secure_err
) {
    *ran = ctor_ran;
    *pagesz = ctor_pagesz;
    *pagesz_err = ctor_pagesz_errno;
    *secure = ctor_secure;
    *secure_err = ctor_secure_errno;
}
