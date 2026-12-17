/* Choisit la disposition du clavier macOS : clavier IDENTIFIANT...
 * (ex. com.apple.keylayout.French-PC). Sans argument, liste les dispositions. */
#include <stdio.h>
#include <string.h>
typedef const void *ref;
ref TISCreateInputSourceList(ref props, unsigned char all);
ref TISGetInputSourceProperty(ref, ref key);
int TISEnableInputSource(ref), TISSelectInputSource(ref), TISDisableInputSource(ref);
extern ref kTISPropertyInputSourceID;
long CFArrayGetCount(ref);
ref CFArrayGetValueAtIndex(ref, long);
unsigned char CFStringGetCString(ref, char *, long, unsigned);
int CFRunLoopRunInMode(ref, double, unsigned char);
extern ref kCFRunLoopDefaultMode;
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    ref l = TISCreateInputSourceList(0, 1);
    long n = l ? CFArrayGetCount(l) : 0;
    printf("clavier : %ld sources\n", n);
    for (long i = 0; i < n; i++) {
        ref s = CFArrayGetValueAtIndex(l, i);
        char id[200] = "";
        CFStringGetCString(TISGetInputSourceProperty(s, kTISPropertyInputSourceID), id, sizeof id, 0x08000100);
        if (argc < 2 || argv[1][0] == '-') printf("clavier : %s\n", id);
        else for (int k = 1; k < argc; k++) if (!strcmp(id, argv[k])) {
            int a = TISEnableInputSource(s), b = TISSelectInputSource(s);
            printf("clavier : %s activé (%d), choisi (%d)\n", id, a, b);
        }
    }
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 2, 0);
    return 0;
}
