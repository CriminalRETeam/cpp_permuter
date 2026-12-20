void setup(void);
double next(void);
int check(void)
{
    setup();
    if (next()) return 1;
    return 0;
}
