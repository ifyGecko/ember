/*
 * gl.h - The host's OpenGL for uam-gfx-view: the functions it uses, found at run time, and a
 * context without a window. The program links EGL alone; the functions come from the context, so
 * that one binary runs on any driver.
 */
#ifndef GFX_VIEW_GL_H
#define GFX_VIEW_GL_H

#include <stdbool.h>
#include <stddef.h>

#include <GL/glcorearb.h>

/* OpenGL 4.5 core, by its name without `gl` */
#define GV_GL_FUNCTIONS(X)                                                                        \
    X(PFNGLACTIVETEXTUREPROC, ActiveTexture) X(PFNGLATTACHSHADERPROC, AttachShader)               \
    X(PFNGLBINDBUFFERPROC, BindBuffer) X(PFNGLBINDBUFFERBASEPROC, BindBufferBase)                 \
    X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer) X(PFNGLBINDSAMPLERPROC, BindSampler)             \
    X(PFNGLBINDTEXTUREPROC, BindTexture) X(PFNGLBINDVERTEXARRAYPROC, BindVertexArray)             \
    X(PFNGLBLENDCOLORPROC, BlendColor) X(PFNGLBLENDEQUATIONSEPARATEPROC, BlendEquationSeparate)   \
    X(PFNGLBLENDFUNCSEPARATEPROC, BlendFuncSeparate) X(PFNGLBUFFERDATAPROC, BufferData)           \
    X(PFNGLBUFFERSUBDATAPROC, BufferSubData)                                                      \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus) X(PFNGLCLEARPROC, Clear)           \
    X(PFNGLCLEARBUFFERFVPROC, ClearBufferfv) X(PFNGLCLEARCOLORPROC, ClearColor)                   \
    X(PFNGLCLEARDEPTHPROC, ClearDepth) X(PFNGLCLEARSTENCILPROC, ClearStencil)                     \
    X(PFNGLCLIPCONTROLPROC, ClipControl) X(PFNGLCOLORMASKPROC, ColorMask)                         \
    X(PFNGLCOLORMASKIPROC, ColorMaski) X(PFNGLCOMPILESHADERPROC, CompileShader)                   \
    X(PFNGLCOPYIMAGESUBDATAPROC, CopyImageSubData) X(PFNGLCREATEPROGRAMPROC, CreateProgram)       \
    X(PFNGLCREATESHADERPROC, CreateShader) X(PFNGLCULLFACEPROC, CullFace)                         \
    X(PFNGLDELETEBUFFERSPROC, DeleteBuffers) X(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers)   \
    X(PFNGLDELETEPROGRAMPROC, DeleteProgram) X(PFNGLDELETESAMPLERSPROC, DeleteSamplers)           \
    X(PFNGLDELETESHADERPROC, DeleteShader) X(PFNGLDELETETEXTURESPROC, DeleteTextures)             \
    X(PFNGLDELETEVERTEXARRAYSPROC, DeleteVertexArrays) X(PFNGLDEPTHFUNCPROC, DepthFunc)           \
    X(PFNGLDEPTHMASKPROC, DepthMask) X(PFNGLDEPTHRANGEPROC, DepthRange)                           \
    X(PFNGLDISABLEPROC, Disable) X(PFNGLDISABLEIPROC, Disablei)                                   \
    X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, DisableVertexAttribArray)                                \
    X(PFNGLDRAWARRAYSPROC, DrawArrays) X(PFNGLDRAWBUFFERSPROC, DrawBuffers)                       \
    X(PFNGLDRAWELEMENTSPROC, DrawElements) X(PFNGLENABLEPROC, Enable)                             \
    X(PFNGLENABLEIPROC, Enablei) X(PFNGLENABLEVERTEXATTRIBARRAYPROC, EnableVertexAttribArray)     \
    X(PFNGLFINISHPROC, Finish) X(PFNGLFRAMEBUFFERTEXTURE2DPROC, FramebufferTexture2D)             \
    X(PFNGLFRONTFACEPROC, FrontFace) X(PFNGLGENBUFFERSPROC, GenBuffers)                           \
    X(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers) X(PFNGLGENSAMPLERSPROC, GenSamplers)             \
    X(PFNGLGENTEXTURESPROC, GenTextures) X(PFNGLGENVERTEXARRAYSPROC, GenVertexArrays)             \
    X(PFNGLGETERRORPROC, GetError) X(PFNGLGETGRAPHICSRESETSTATUSPROC, GetGraphicsResetStatus)     \
    X(PFNGLGETINTEGERVPROC, GetIntegerv) X(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog)         \
    X(PFNGLGETPROGRAMIVPROC, GetProgramiv) X(PFNGLGETSHADERINFOLOGPROC, GetShaderInfoLog)         \
    X(PFNGLGETSHADERIVPROC, GetShaderiv) X(PFNGLGETSTRINGPROC, GetString)                         \
    X(PFNGLLINKPROGRAMPROC, LinkProgram) X(PFNGLPIXELSTOREIPROC, PixelStorei)                     \
    X(PFNGLPOLYGONOFFSETPROC, PolygonOffset) X(PFNGLPROVOKINGVERTEXPROC, ProvokingVertex)         \
    X(PFNGLREADBUFFERPROC, ReadBuffer) X(PFNGLREADPIXELSPROC, ReadPixels)                         \
    X(PFNGLSAMPLERPARAMETERFVPROC, SamplerParameterfv)                                            \
    X(PFNGLSAMPLERPARAMETERIPROC, SamplerParameteri) X(PFNGLSCISSORPROC, Scissor)                 \
    X(PFNGLSHADERSOURCEPROC, ShaderSource)                                                        \
    X(PFNGLSTENCILFUNCSEPARATEPROC, StencilFuncSeparate) X(PFNGLSTENCILMASKPROC, StencilMask)     \
    X(PFNGLSTENCILMASKSEPARATEPROC, StencilMaskSeparate)                                          \
    X(PFNGLSTENCILOPSEPARATEPROC, StencilOpSeparate) X(PFNGLTEXSTORAGE2DPROC, TexStorage2D)       \
    X(PFNGLTEXSUBIMAGE2DPROC, TexSubImage2D) X(PFNGLUNIFORM1IPROC, Uniform1i)                     \
    X(PFNGLGETUNIFORMLOCATIONPROC, GetUniformLocation) X(PFNGLUSEPROGRAMPROC, UseProgram)         \
    X(PFNGLVERTEXATTRIB4FVPROC, VertexAttrib4fv)                                                  \
    X(PFNGLVERTEXATTRIBPOINTERPROC, VertexAttribPointer) X(PFNGLVIEWPORTPROC, Viewport)           \
    X(PFNGLVIEWPORTINDEXEDFPROC, ViewportIndexedf)

typedef struct gv_gl_table {
#define X(type, name) type name;
    GV_GL_FUNCTIONS(X)
#undef X
} gv_gl_table;
extern gv_gl_table gl;      /* of the current context */

/* Fill `gl` through `find`. False, with the reason on stderr: a function is missing. */
bool gv_gl_load(void *(*find)(const char *name));

/* An OpenGL 4.5 core context with no window and no display server, made current. False, with the
 * reason in `why`: this machine gives none. */
bool gv_headless_open(char *why, size_t n);
void gv_headless_close(void);

#endif /* GFX_VIEW_GL_H */
