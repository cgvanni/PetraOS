/* wow64cpp.cpp -- 32-bit x86 C++ RTTI and exception-handling regression test
 * running inside PetraOS WoW64 against SysWOW64/vcruntime140.dll and ntdll.dll. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <typeinfo>
#include <exception>

/* Minimal freestanding C++ runtime glue for x86 /nodefaultlib. */
extern "C" int __cdecl __uncaught_exceptions(void);
void *operator new(size_t n) { return malloc(n ? n : 1); }
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
type_info::~type_info() noexcept {}
struct __type_info_node {
    void *_MemPtr;
    struct __type_info_node *_Next;
};
__type_info_node __type_info_root_node = {nullptr, nullptr};
namespace std
{
int uncaught_exceptions() noexcept { return __uncaught_exceptions(); }
} // namespace std

static int g_fail = 0;

static void check(int cond, const char *name)
{
    if (!cond) {
        printf("wow64cpp: FAIL %s\n", name);
        g_fail++;
    }
}

/* ----------------------------------------------------------- RTTI hierarchy */

struct BaseA {
    int a;
    BaseA() : a(11) {}
    virtual ~BaseA() {}
    virtual int id() const { return 1; }
};

struct BaseB {
    int b;
    BaseB() : b(22) {}
    virtual ~BaseB() {}
    virtual int tag() const { return 2; }
};

struct DerivedAB : BaseA, BaseB {
    int c;
    DerivedAB() : c(33) {}
    int id() const override { return 3; }
    int tag() const override { return 4; }
};

struct Unrelated {
    int u;
    Unrelated() : u(99) {}
    virtual ~Unrelated() {}
};

struct VBase {
    int v;
    VBase() : v(77) {}
    virtual ~VBase() {}
};

struct VLeft : virtual VBase {
    int l;
    VLeft() : l(10) {}
};

struct VRight : virtual VBase {
    int r;
    VRight() : r(20) {}
};

struct VDiamond : VLeft, VRight {
    int d;
    VDiamond() : d(30) {}
};

struct PrivDerived : private BaseA {
    int p;
    PrivDerived() : p(55) {}
    BaseA *as_base() { return this; }
};

static void test_rtti(void)
{
    DerivedAB dab;
    BaseA *pa = &dab;
    BaseB *pb = &dab;

    /* Valid downcast and cross-cast */
    DerivedAB *d1 = dynamic_cast<DerivedAB *>(pa);
    DerivedAB *d2 = dynamic_cast<DerivedAB *>(pb);
    BaseB *cb = dynamic_cast<BaseB *>(pa);
    BaseA *ca = dynamic_cast<BaseA *>(pb);
    check(d1 == &dab && d1->c == 33, "dynamic_cast BaseA* -> DerivedAB*");
    check(d2 == &dab && d2->c == 33, "dynamic_cast BaseB* -> DerivedAB*");
    check(cb == pb && cb->b == 22, "dynamic_cast cross-cast BaseA* -> BaseB*");
    check(ca == pa && ca->a == 11, "dynamic_cast cross-cast BaseB* -> BaseA*");

    /* dynamic_cast<void*> returns complete object */
    check(dynamic_cast<void *>(pb) == static_cast<void *>(&dab),
          "dynamic_cast<void*> from secondary base");

    /* Wrong pointer cast MUST return NULL (never raw non-null input) */
    BaseA plain_a;
    BaseA *p_plain = &plain_a;
    check(dynamic_cast<DerivedAB *>(p_plain) == nullptr, "wrong downcast returns NULL");
    check(dynamic_cast<Unrelated *>(pa) == nullptr, "cast to Unrelated returns NULL");
    check(dynamic_cast<BaseB *>(p_plain) == nullptr, "wrong cross-cast returns NULL");
    BaseA *null_a = nullptr;
    check(dynamic_cast<DerivedAB *>(null_a) == nullptr, "dynamic_cast on NULL returns NULL");

    /* Virtual inheritance diamond */
    VDiamond vd;
    VBase *pvb = &vd;
    VLeft *pvl = dynamic_cast<VLeft *>(pvb);
    VRight *pvr = dynamic_cast<VRight *>(pvb);
    VDiamond *pvd = dynamic_cast<VDiamond *>(pvb);
    check(pvl == &vd && pvl->l == 10, "virtual base -> VLeft*");
    check(pvr == &vd && pvr->r == 20, "virtual base -> VRight*");
    check(pvd == &vd && pvd->d == 30 && pvd->v == 77, "virtual base -> VDiamond*");
    check(dynamic_cast<VRight *>(pvl) == pvr, "virtual cross-cast VLeft* -> VRight*");

    /* Private inheritance must reject cross-cast from private base */
    PrivDerived pd;
    BaseA *priv_a = pd.as_base();
    check(dynamic_cast<PrivDerived *>(priv_a) == nullptr, "private base downcast rejected");

    /* typeid & std::type_info comparisons / hashing */
    const std::type_info &ti_a = typeid(*pa);
    const std::type_info &ti_b = typeid(*pb);
    const std::type_info &ti_plain = typeid(*p_plain);
    check(ti_a == ti_b, "typeid(*pa) == typeid(*pb) for same DerivedAB");
    check(ti_a == typeid(DerivedAB), "typeid(*pa) == typeid(DerivedAB)");
    check(ti_a != ti_plain, "typeid(DerivedAB) != typeid(BaseA)");
    check(ti_a.hash_code() == ti_b.hash_code(), "type_info::hash_code equal for same type");
    check(ti_a.name() != nullptr && strstr(ti_a.name(), "DerivedAB") != nullptr,
          "type_info::name contains DerivedAB");

    /* Failed reference dynamic_cast throws std::bad_cast (catchable as bad_cast and std::exception)
     */
    int caught_bc = 0;
    try {
        BaseA &ra = plain_a;
        DerivedAB &bad = dynamic_cast<DerivedAB &>(ra);
        (void)bad;
    } catch (const std::bad_cast &e) {
        caught_bc = (e.what() != nullptr) ? 1 : 0;
    }
    check(caught_bc == 1, "failed ref dynamic_cast throws std::bad_cast");

    int caught_bc_as_exc = 0;
    try {
        BaseA &ra = plain_a;
        (void)dynamic_cast<Unrelated &>(ra);
    } catch (const std::exception &e) {
        caught_bc_as_exc = (e.what() != nullptr) ? 1 : 0;
    }
    check(caught_bc_as_exc == 1, "std::bad_cast catchable as std::exception");

    /* typeid(*nullptr) throws std::bad_typeid */
    int caught_bt = 0;
    try {
        volatile BaseA *np = nullptr;
        const std::type_info &t = typeid(*const_cast<BaseA *>(np));
        (void)t;
    } catch (const std::bad_typeid &e) {
        caught_bt = (e.what() != nullptr) ? 1 : 0;
    }
    check(caught_bt == 1, "typeid(*nullptr) throws std::bad_typeid");

    printf("wow64cpp: RTTI ok\n");
}

/* ----------------------------------------------------- Exception handling */

static char g_unwind_log[64];
static int g_unwind_pos = 0;
static int g_exc_live = 0;
static int g_exc_dtors = 0;

struct ScopeGuard {
    char tag;
    explicit ScopeGuard(char t) : tag(t) {}
    ~ScopeGuard()
    {
        if (g_unwind_pos < (int)sizeof(g_unwind_log) - 1) {
            g_unwind_log[g_unwind_pos++] = tag;
        }

        g_unwind_log[g_unwind_pos] = 0;
    }
};

struct MyErrBase {
    int code;
    explicit MyErrBase(int c) : code(c) { g_exc_live++; }
    MyErrBase(const MyErrBase &o) : code(o.code) { g_exc_live++; }
    virtual ~MyErrBase()
    {
        g_exc_live--;
        g_exc_dtors++;
    }
    virtual int kind() const { return 1; }
};

struct MyErrDerived : MyErrBase {
    int extra;
    MyErrDerived(int c, int e) : MyErrBase(c), extra(e) {}
    MyErrDerived(const MyErrDerived &o) : MyErrBase(o), extra(o.extra) {}
    int kind() const override { return 2; }
};

static void __declspec(noinline) throw_inner(int mode)
{
    ScopeGuard g1('1');
    ScopeGuard g2('2');

    if (mode == 1) {
        throw MyErrDerived(42, 99);
    }

    if (mode == 2) {
        throw 12345;
    }
}

static void __declspec(noinline) throw_middle(int mode)
{
    ScopeGuard g3('3');
    throw_inner(mode);
}

static void test_exceptions(void)
{
    /* Multi-frame unwinding order + catch derived as base reference */
    g_unwind_pos = 0;
    g_unwind_log[0] = 0;
    g_exc_live = 0;
    g_exc_dtors = 0;
    int got_code = 0, got_kind = 0, got_extra = 0;
    try {
        ScopeGuard g4('4');
        throw_middle(1);
    } catch (const MyErrBase &e) {
        got_code = e.code;
        got_kind = e.kind();
        const MyErrDerived *d = dynamic_cast<const MyErrDerived *>(&e);
        got_extra = d ? d->extra : -1;
    }
    check(strcmp(g_unwind_log, "2134") == 0, "multi-frame RAII unwind order 2134");
    check(got_code == 42 && got_kind == 2 && got_extra == 99,
          "caught derived as base ref + dynamic_cast");
    check(g_exc_live == 0 && g_exc_dtors >= 1, "thrown exception object destroyed exactly once");

    /* Rethrow (throw;) preserves exact object and destroys it once */
    g_exc_live = 0;
    g_exc_dtors = 0;
    int rethrown_ok = 0;
    try {
        try {
            throw MyErrDerived(7, 88);
        } catch (MyErrBase &e) {
            check(e.code == 7 && e.kind() == 2, "inner catch before rethrow");
            throw;
        }
    } catch (const MyErrDerived &d) {
        rethrown_ok = (d.code == 7 && d.extra == 88);
    }
    check(rethrown_ok == 1, "rethrow preserves derived type and fields");
    check(g_exc_live == 0 && g_exc_dtors == 1, "rethrow destroys exception object once");

    /* Nested try/catch inside catch handler + catch(...) */
    int nested_ok = 0;
    try {
        throw_middle(2);
    } catch (...) {
        try {
            throw MyErrBase(55);
        } catch (const MyErrBase &e) {
            nested_ok = (e.code == 55);
        }
    }
    check(nested_ok == 1, "nested try/catch inside catch(...)");

    /* uncaught_exceptions() inside destructor during unwinding */
    int saw_uncaught = 0;
    struct UncaughtProbe {
        int *out;
        ~UncaughtProbe() { *out = std::uncaught_exceptions(); }
    };
    try {
        UncaughtProbe up{&saw_uncaught};
        throw 77;
    } catch (int v) {
        check(v == 77, "caught int 77");
    }
    check(saw_uncaught == 1, "std::uncaught_exceptions() == 1 during unwind");
    check(std::uncaught_exceptions() == 0, "std::uncaught_exceptions() == 0 after catch");

    printf("wow64cpp: exceptions ok\n");
}

int main(void)
{
    check(sizeof(void *) == 4, "32-bit x86 binary");
    test_rtti();
    test_exceptions();

    if (g_fail == 0) {
        printf("WOW64CPP PASS\n");
        return 0;
    }

    printf("WOW64CPP FAIL (%d failures)\n", g_fail);
    return 1;
}
