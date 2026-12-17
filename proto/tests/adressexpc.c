/* Adresse XPC (endpoint) d'un service nommé : description et encodage (pour reproduire celles de launchd). */
extern void *dlsym(void *, const char *); extern int printf(const char *, ...); extern char *getenv(const char *);
#define F(t, n) t (*n)() = (t (*)())dlsym((void *)-2, #n)
int main(void)
{
    F(int, setvbuf); setvbuf(*(void **)dlsym((void *)-2, "__stdoutp"), 0L, 2, 0L);
    F(void *, xpc_connection_create_mach_service); F(void *, xpc_endpoint_create); F(char *, xpc_copy_description);
    F(void *, xpc_dictionary_create); F(void, xpc_dictionary_set_value); F(void, xpc_dictionary_set_string); F(void *, xpc_connection_send_message_with_reply_sync);
    F(void *, xpc_endpoint_create_bs_named); F(void *, xpc_endpoint_create_bs_service); F(unsigned char *, xpc_make_serialization); F(void *, xpc_endpoint_get_bs_job_handle);
    void *c = xpc_connection_create_mach_service("org.openmac.test", 0L, 0L);
    void *e = xpc_endpoint_create(c);
    printf("simple : %s\n", e ? xpc_copy_description(e) : "nul");
    static unsigned char u[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    void *b = xpc_endpoint_create_bs_named("org.openmac.test", 0L, u);
    void *b2 = xpc_endpoint_create_bs_service("org.openmac.test", u, 0L);
    printf("bs2 : %s ; poignées %p %p\n", b2 ? xpc_copy_description(b2) : "nul", b ? xpc_endpoint_get_bs_job_handle(b) : 0, b2 ? xpc_endpoint_get_bs_job_handle(b2) : 0);
    printf("bs : %s\n", b ? xpc_copy_description(b) : "nul");
    void *d = xpc_dictionary_create(0L, 0L, 0L);
    xpc_dictionary_set_string(d, "nom", "essai");
    xpc_dictionary_set_value(d, "simple", e);
    if (b) xpc_dictionary_set_value(d, "bs", b);
    if (b2) xpc_dictionary_set_value(d, "bs2", b2);
    printf("dictionnaire : %s\n", xpc_copy_description(d));
    unsigned long n = 0;
    unsigned char *z = xpc_make_serialization(d, &n);
    printf("sérialisé %lu octets :", n);
    for (unsigned long i = 0; z && i < n; i++) printf("%s%02x", i % 4 ? "" : " ", z[i]);
    printf("\n");
    return 0;
}
