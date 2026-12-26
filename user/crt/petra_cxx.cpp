/* petra_cxx.cpp -- Clean-room C++ runtime (operator new/delete, type_info,
 * eh vector ctor/dtor, std::_X* throw helpers, and minimal MSVC STL locale/iostream
 * support) for PetraOS C++ programs built with /Zl /GS- and linked with /nodefaultlib.
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <new>
#include <stdexcept>
#include <typeinfo>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <malloc.h>
#include <iostream>
#include <fstream>
#include <locale>

#pragma warning(disable: 4100 4273 4996)

/* Define type_info's vftable (??_7type_info@@6B@) and root node without libvcruntime.lib. */
struct __type_info_node {
    void *_MemPtr;
    __type_info_node *_Next;
};
__type_info_node __type_info_root_node = { nullptr, nullptr };

type_info::~type_info() noexcept {}

extern "C" int __cdecl _callnewh(size_t size);
extern "C" int __cdecl __uncaught_exceptions(void);

/* --------------------------------------------------- eh vector ctor / dtor (??_L / ??_M) */

void __cdecl petra_ehvec_ctor(
    void *ptr, size_t size, size_t count,
    void (__cdecl *ctor)(void *), void (__cdecl *dtor)(void *))
{
    char *p = static_cast<char *>(ptr);
    size_t i = 0;
    try {
        for (; i < count; ++i)
            ctor(p + i * size);
    } catch (...) {
        while (i > 0) {
            --i;
            if (dtor) dtor(p + i * size);
        }
        throw;
    }
}

void __cdecl petra_ehvec_dtor(
    void *ptr, size_t size, size_t count,
    void (__cdecl *dtor)(void *))
{
    char *p = static_cast<char *>(ptr);
    for (size_t i = count; i-- > 0; )
        dtor(p + i * size);
}

#pragma comment(linker, "/alternatename:??_L@YAXPEAX_K1P6AX0@Z2@Z=?petra_ehvec_ctor@@YAXPEAX_K1P6AX0@Z2@Z")
#pragma comment(linker, "/alternatename:??_M@YAXPEAX_K1P6AX0@Z@Z=?petra_ehvec_dtor@@YAXPEAX_K1P6AX0@Z@Z")

/* --------------------------------------------------- operator new / delete */

static void *petra_alloc_throw(size_t sz)
{
    size_t req = sz ? sz : 1;
    for (;;) {
        void *p = std::malloc(req);
        if (p) return p;
        if (!_callnewh(req))
            throw std::bad_alloc();
    }
}

static void *petra_aligned_alloc_throw(size_t sz, size_t al)
{
    size_t req = sz ? sz : 1;
    for (;;) {
        void *p = _aligned_malloc(req, al);
        if (p) return p;
        if (!_callnewh(req))
            throw std::bad_alloc();
    }
}

void *__cdecl operator new(size_t sz)                                        { return petra_alloc_throw(sz); }
void *__cdecl operator new[](size_t sz)                                      { return petra_alloc_throw(sz); }
void *__cdecl operator new(size_t sz, const std::nothrow_t &) noexcept       { return std::malloc(sz ? sz : 1); }
void *__cdecl operator new[](size_t sz, const std::nothrow_t &) noexcept     { return std::malloc(sz ? sz : 1); }
void *__cdecl operator new(size_t sz, std::align_val_t al)                   { return petra_aligned_alloc_throw(sz, static_cast<size_t>(al)); }
void *__cdecl operator new[](size_t sz, std::align_val_t al)                 { return petra_aligned_alloc_throw(sz, static_cast<size_t>(al)); }
void *__cdecl operator new(size_t sz, std::align_val_t al, const std::nothrow_t &) noexcept   { return _aligned_malloc(sz ? sz : 1, static_cast<size_t>(al)); }
void *__cdecl operator new[](size_t sz, std::align_val_t al, const std::nothrow_t &) noexcept { return _aligned_malloc(sz ? sz : 1, static_cast<size_t>(al)); }

void __cdecl operator delete(void *p) noexcept                               { std::free(p); }
void __cdecl operator delete(void *p, size_t) noexcept                       { std::free(p); }
void __cdecl operator delete[](void *p) noexcept                             { std::free(p); }
void __cdecl operator delete[](void *p, size_t) noexcept                     { std::free(p); }
void __cdecl operator delete(void *p, const std::nothrow_t &) noexcept       { std::free(p); }
void __cdecl operator delete[](void *p, const std::nothrow_t &) noexcept     { std::free(p); }
void __cdecl operator delete(void *p, std::align_val_t) noexcept             { _aligned_free(p); }
void __cdecl operator delete(void *p, size_t, std::align_val_t) noexcept     { _aligned_free(p); }
void __cdecl operator delete[](void *p, std::align_val_t) noexcept           { _aligned_free(p); }
void __cdecl operator delete[](void *p, size_t, std::align_val_t) noexcept   { _aligned_free(p); }

namespace std {

const nothrow_t nothrow{};

bool __cdecl uncaught_exception() noexcept
{
    return __uncaught_exceptions() > 0;
}

/* --------------------------------------------------- MSVC STL exception throw helpers */

__declspec(noreturn) void __cdecl _Xbad_alloc()                   { throw bad_alloc(); }
__declspec(noreturn) void __cdecl _Xinvalid_argument(const char *m) { throw invalid_argument(m ? m : "invalid argument"); }
__declspec(noreturn) void __cdecl _Xlength_error(const char *m)   { throw length_error(m ? m : "length error"); }
__declspec(noreturn) void __cdecl _Xout_of_range(const char *m)   { throw out_of_range(m ? m : "out of range"); }
__declspec(noreturn) void __cdecl _Xoverflow_error(const char *m) { throw overflow_error(m ? m : "overflow error"); }
__declspec(noreturn) void __cdecl _Xruntime_error(const char *m)  { throw runtime_error(m ? m : "runtime error"); }
__declspec(noreturn) void __cdecl _Xbad_function_call()           { throw runtime_error("bad function call"); }
__declspec(noreturn) void __cdecl _Throw_C_error(int)             { throw runtime_error("C runtime error"); }
__declspec(noreturn) void __cdecl _Throw_Cpp_error(int)           { throw runtime_error("C++ thread/mutex error"); }
const char *__cdecl _Syserror_map(int)                            { return "system error"; }
int __cdecl _Winerror_map(int err)                                { return err; }

/* --------------------------------------------------- std::_Lockit */

static CRITICAL_SECTION g_stl_locks[4];
static INIT_ONCE        g_stl_locks_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK petra_init_stl_locks(PINIT_ONCE, PVOID, PVOID *)
{
    for (int i = 0; i < 4; ++i)
        InitializeCriticalSection(&g_stl_locks[i]);
    return TRUE;
}

static CRITICAL_SECTION *petra_get_stl_lock(int kind)
{
    InitOnceExecuteOnce(&g_stl_locks_once, petra_init_stl_locks, nullptr, nullptr);
    return &g_stl_locks[(unsigned)kind & 3u];
}

void __cdecl _Lockit::_Lockit_ctor(int kind) noexcept
{
    EnterCriticalSection(petra_get_stl_lock(kind));
}

void __cdecl _Lockit::_Lockit_dtor(int kind) noexcept
{
    LeaveCriticalSection(petra_get_stl_lock(kind));
}

void __cdecl _Lockit::_Lockit_ctor(_Lockit *self) noexcept
{
    self->_Locktype = 0;
    _Lockit_ctor(0);
}

void __cdecl _Lockit::_Lockit_ctor(_Lockit *self, int kind) noexcept
{
    self->_Locktype = kind;
    _Lockit_ctor(kind);
}

void __cdecl _Lockit::_Lockit_dtor(_Lockit *self) noexcept
{
    _Lockit_dtor(self->_Locktype);
}

_Lockit::_Lockit() noexcept : _Locktype(0)          { _Lockit_ctor(0); }
_Lockit::_Lockit(int kind) noexcept : _Locktype(kind) { _Lockit_ctor(kind); }
_Lockit::~_Lockit() noexcept                        { _Lockit_dtor(_Locktype); }

/* --------------------------------------------------- std::_Facet_Register */

struct PetraFacetNode {
    PetraFacetNode *next;
    _Facet_base    *facet;
};

static PetraFacetNode *g_facet_list = nullptr;
static bool            g_facet_atexit_set = false;

static void __cdecl petra_cleanup_facets()
{
    PetraFacetNode *cur = g_facet_list;
    g_facet_list = nullptr;
    while (cur) {
        PetraFacetNode *next = cur->next;
        if (cur->facet)
            delete cur->facet->_Decref();
        std::free(cur);
        cur = next;
    }
}

void __cdecl _Facet_Register(_Facet_base *pf)
{
    if (!pf) return;
    PetraFacetNode *n = static_cast<PetraFacetNode *>(std::malloc(sizeof(PetraFacetNode)));
    if (!n) return;
    n->facet = pf;
    n->next = g_facet_list;
    g_facet_list = n;
    if (!g_facet_atexit_set) {
        g_facet_atexit_set = true;
        std::atexit(petra_cleanup_facets);
    }
}

/* --------------------------------------------------- std::_Locinfo */

void __cdecl _Locinfo::_Locinfo_ctor(_Locinfo *self, const char *name)
{
    self->_Oldlocname = "C";
    self->_Newlocname = (name && name[0]) ? name : "C";
}

void __cdecl _Locinfo::_Locinfo_ctor(_Locinfo *self, int, const char *name)
{
    _Locinfo_ctor(self, name);
}

void __cdecl _Locinfo::_Locinfo_dtor(_Locinfo *)
{
}

_Locinfo &__cdecl _Locinfo::_Locinfo_Addcats(_Locinfo *self, int, const char *name)
{
    if (name && name[0])
        self->_Newlocname = name;
    return *self;
}

/* --------------------------------------------------- std::locale */

int locale::id::_Id_cnt = 0;
locale::_Locimp *locale::_Locimp::_Clocptr = nullptr;
locale::id ctype<char>::id;
locale::id ctype<wchar_t>::id;

static locale::_Locimp *g_global_locale = nullptr;

locale::_Locimp *__cdecl locale::_Locimp::_New_Locimp(bool transparent)
{
    return new _Locimp(transparent);
}

locale::_Locimp *__cdecl locale::_Locimp::_New_Locimp(const _Locimp &right)
{
    return new _Locimp(right);
}

void __cdecl locale::_Locimp::_Locimp_ctor(_Locimp *self, const _Locimp &right)
{
    if (right._Facetcount > 0 && right._Facetvec) {
        self->_Facetvec = static_cast<facet **>(std::malloc(right._Facetcount * sizeof(facet *)));
        if (self->_Facetvec) {
            self->_Facetcount = right._Facetcount;
            for (size_t i = 0; i < right._Facetcount; ++i) {
                self->_Facetvec[i] = right._Facetvec[i];
                if (self->_Facetvec[i])
                    self->_Facetvec[i]->_Incref();
            }
        }
    }
}

void __cdecl locale::_Locimp::_Locimp_dtor(_Locimp *self)
{
    _Lockit lock(_LOCK_LOCALE);
    if (self->_Facetvec) {
        for (size_t i = self->_Facetcount; i-- > 0; ) {
            if (self->_Facetvec[i])
                delete self->_Facetvec[i]->_Decref();
        }
        std::free(self->_Facetvec);
        self->_Facetvec = nullptr;
        self->_Facetcount = 0;
    }
}

void __cdecl locale::_Locimp::_Locimp_Addfac(_Locimp *self, facet *pf, size_t id)
{
    _Lockit lock(_LOCK_LOCALE);
    if (id >= self->_Facetcount) {
        size_t new_cnt = id + 8;
        facet **nv = static_cast<facet **>(std::realloc(self->_Facetvec, new_cnt * sizeof(facet *)));
        if (!nv) _Xbad_alloc();
        for (size_t i = self->_Facetcount; i < new_cnt; ++i)
            nv[i] = nullptr;
        self->_Facetvec = nv;
        self->_Facetcount = new_cnt;
    }
    if (pf) pf->_Incref();
    if (self->_Facetvec[id])
        delete self->_Facetvec[id]->_Decref();
    self->_Facetvec[id] = pf;
}

locale::_Locimp *__cdecl locale::_Init(bool do_incref)
{
    _Lockit lock(_LOCK_LOCALE);
    if (!g_global_locale) {
        _Locimp *imp = _Locimp::_New_Locimp(false);
        imp->_Catmask = all;
        imp->_Name = "C";
        imp->_Incref(); /* keep alive for process lifetime */
        _Locimp::_Clocptr = imp;
        g_global_locale = imp;
    }
    if (do_incref)
        g_global_locale->_Incref();
    return g_global_locale;
}

locale::_Locimp *__cdecl locale::_Getgloballocale()
{
    return g_global_locale ? g_global_locale : _Init(false);
}

void __cdecl locale::_Setgloballocale(void *p)
{
    _Lockit lock(_LOCK_LOCALE);
    g_global_locale = static_cast<_Locimp *>(p);
}

const locale &__cdecl locale::classic()
{
    _Init(false);
    static const locale s_classic(_Secret_locale_construct_tag{}, _Locimp::_Clocptr);
    return s_classic;
}

locale __cdecl locale::global(const locale &loc)
{
    _Lockit lock(_LOCK_LOCALE);
    locale prev;
    if (loc._Ptr) {
        loc._Ptr->_Incref();
        g_global_locale = loc._Ptr;
    }
    return prev;
}

/* --------------------------------------------------- std::ios_base */

int  ios_base::_Index = 0;
bool ios_base::_Sync  = true;

static size_t g_stdstr_count = 0;

void __cdecl ios_base::_Addstd(ios_base *p)
{
    if (!p) return;
    _Lockit lock(_LOCK_STREAM);
    if (p->_Stdstr == 0)
        p->_Stdstr = ++g_stdstr_count;
}

void __cdecl ios_base::_Ios_base_dtor(ios_base *p)
{
    if (!p) return;
    if (p->_Stdstr == 0) {
        p->_Tidy();
        delete p->_Ploc;
        p->_Ploc = nullptr;
    }
}

/* --------------------------------------------------- std::_Fiopen */

static const char *petra_openmode_str(ios_base::openmode mode)
{
    int m = static_cast<int>(mode) & ~(static_cast<int>(ios_base::ate) | static_cast<int>(ios_base::binary) | static_cast<int>(ios_base::_Nocreate) | static_cast<int>(ios_base::_Noreplace));
    bool bin = (mode & ios_base::binary) != 0;
    switch (m) {
    case ios_base::in:                                         return bin ? "rb"  : "r";
    case ios_base::out:
    case ios_base::out | ios_base::trunc:                      return bin ? "wb"  : "w";
    case ios_base::app:
    case ios_base::out | ios_base::app:                        return bin ? "ab"  : "a";
    case ios_base::in | ios_base::out:                         return bin ? "r+b" : "r+";
    case ios_base::in | ios_base::out | ios_base::trunc:       return bin ? "w+b" : "w+";
    case ios_base::in | ios_base::app:
    case ios_base::in | ios_base::out | ios_base::app:         return bin ? "a+b" : "a+";
    default:                                                   return nullptr;
    }
}

FILE *__cdecl _Fiopen(const char *filename, ios_base::openmode mode, int)
{
    if (!filename) return nullptr;
    const char *ms = petra_openmode_str(mode);
    if (!ms) return nullptr;
    FILE *fp = std::fopen(filename, ms);
    if (fp && (mode & ios_base::ate))
        std::fseek(fp, 0, SEEK_END);
    return fp;
}

FILE *__cdecl _Fiopen(const wchar_t *filename, ios_base::openmode mode, int)
{
    if (!filename) return nullptr;
    const char *ms = petra_openmode_str(mode);
    if (!ms) return nullptr;
    wchar_t wms[8];
    size_t i = 0;
    for (; ms[i] && i < 7; ++i) wms[i] = static_cast<wchar_t>(ms[i]);
    wms[i] = 0;
    FILE *fp = _wfopen(filename, wms);
    if (fp && (mode & ios_base::ate))
        std::fseek(fp, 0, SEEK_END);
    return fp;
}

/* --------------------------------------------------- Standard streams (cout, cerr, clog, cin) */
#pragma warning(disable: 4073)
#pragma init_seg(lib)

static filebuf g_cout_buf(stdout);
static filebuf g_cerr_buf(stderr);
static filebuf g_cin_buf(stdin);

ostream cout(&g_cout_buf);
ostream cerr(&g_cerr_buf);
ostream clog(&g_cerr_buf);
istream cin(&g_cin_buf);

ostream *_Ptr_cout = &cout;
ostream *_Ptr_cerr = &cerr;
ostream *_Ptr_clog = &clog;
istream *_Ptr_cin  = &cin;

struct PetraStdStreamFlusher {
    PetraStdStreamFlusher() {
        cerr.setf(ios_base::unitbuf);
        cin.tie(&cout);
        cerr.tie(&cout);
    }
    ~PetraStdStreamFlusher() {
        cout.flush();
        cerr.flush();
        clog.flush();
    }
};
static PetraStdStreamFlusher g_petra_std_flusher;

} /* namespace std */
