#ifndef ACTIVITE_H
#define ACTIVITE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
/* activite.c : charge de l'ordinateur et consommation des programmes macOS */
int activite_pids(pid_t *v, int max);
bool activite_taskinfo(pid_t pid, uint8_t *o);
void activite_bsdinfo(pid_t pid, uint8_t *o);
size_t activite_rusage(pid_t pid, int variante, uint8_t *o);
int activite_cpus(uint32_t (*v)[4], int max);
void activite_memoire(uint32_t o[38]);
uint32_t activite_memoire_libre(void); /* pour cent */
int activite_fils(int *taches);
void activite_tache(int32_t o[12]);
void activite_vm(int32_t o[128]);
void activite_energie(uint64_t v[12]);
size_t activite_args(pid_t pid, uint8_t *o, size_t cap);
void activite_disques(uint64_t v[4]);
void activite_reseau(const char *carte, uint64_t v[4]);
void activite_swap(uint8_t o[32]);
#endif
