void setup(void);
double next(void);
int check(void)
{
    int cond;
    setup();
    cond = !!(next());
    if (cond) return 1;
    return 0;
}
