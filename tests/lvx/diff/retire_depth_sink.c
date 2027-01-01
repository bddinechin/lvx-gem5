typedef double real_t;
int sink(real_t *p, real_t s) { if (s != 0.) { p[0] = s; return 1; } return 0; }
