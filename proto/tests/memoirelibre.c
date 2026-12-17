/* host_statistics64(HOST_VM_INFO64) : la mémoire libre n'est pas nulle. */
extern void *dlsym(void *, const char *); extern int printf(const char *, ...);
int main(void)
{
    unsigned (*host)(void) = (unsigned (*)(void))dlsym((void *)-2, "mach_host_self");
    int (*st64)(unsigned, int, int *, unsigned *) = (int (*)(unsigned, int, int *, unsigned *))dlsym((void *)-2, "host_statistics64");
    int (*st)(unsigned, int, int *, unsigned *) = (int (*)(unsigned, int, int *, unsigned *))dlsym((void *)-2, "host_statistics");
    int v[40] = {0}, w[16] = {0}; unsigned n = 38, m = 15;
    int r = st64(host(), 4, v, &n), r2 = st(host(), 2, w, &m);
    printf("host_statistics64 -> %d (%u) libres %d actives %d ; host_statistics -> %d libres %d\n", r, n, v[0], v[1], r2, w[0]);
    return !(r == 0 && r2 == 0 && v[0] > 0 && w[0] > 0);
}
