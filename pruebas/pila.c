/* LD_PRELOAD=./pila.so programa: al caerse imprime la pila (biblioteca + desplazamiento) para
 * traducirla con addr2line en el PC de desarrollo. Sin gdb en el Mac. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <ucontext.h>
#include <unistd.h>

static void
sitio(const char *que, void *p)
{
   Dl_info di;
   if (dladdr(p, &di) && di.dli_fname)
      fprintf(stderr, "  %s %s +0x%lx (%s)\n", que, di.dli_fname,
              (unsigned long)((char *)p - (char *)di.dli_fbase), di.dli_sname ? di.dli_sname : "?");
}

static void
al_caer(int sig, siginfo_t *si, void *ctx)
{
   ucontext_t *uc = ctx;
   void **sp = (void **)uc->uc_mcontext.gregs[REG_RSP];
   fprintf(stderr, "señal %d, dirección %p\n", sig, si->si_addr);
   sitio("rip", (void *)uc->uc_mcontext.gregs[REG_RIP]);
   /* sin marcos fiables: todo lo que parezca dirección de código en los primeros 64 huecos */
   for (int i = 0; i < 64; i++)
      sitio("pila", sp[i]);
   _exit(128 + sig);
}

__attribute__((constructor)) static void
pila_init(void)
{
   struct sigaction sa = { .sa_flags = SA_SIGINFO | SA_RESETHAND };
   sa.sa_sigaction = al_caer;
   sigaction(SIGSEGV, &sa, NULL);
   sigaction(SIGABRT, &sa, NULL);
   sigaction(SIGBUS, &sa, NULL);
}
