int imported_add(int value);
int slot = 1;
int *rel = &slot;

int run(void) { return imported_add(*rel); }
