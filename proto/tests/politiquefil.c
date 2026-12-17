/* thread_policy_get(THREAD_EXTENDED_POLICY) : un fil ordinaire est « timeshare ». */
extern void *dlsym(void *, const char *); extern int printf(const char *, ...);
int main(void)
{
    unsigned (*self)(void) = (unsigned (*)(void))dlsym((void *)-2, "mach_thread_self");
    int (*get)(unsigned, int, int *, unsigned *, int *) = (int (*)(unsigned, int, int *, unsigned *, int *))dlsym((void *)-2, "thread_policy_get");
    int info[4] = {7, 7, 7, 7}, def = 7; unsigned cnt = 1;
    int r = get(self(), 1, info, &cnt, &def);
    printf("thread_policy_get -> %d, nombre %u, timeshare %d, défaut %d\n", r, cnt, info[0], def);
    return !(r == 0 && cnt == 1 && info[0] == 1);
}
