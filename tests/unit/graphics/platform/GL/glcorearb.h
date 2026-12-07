#ifndef TEST_GRAPHICS_GLCOREARB_H
#define TEST_GRAPHICS_GLCOREARB_H

typedef unsigned int GLuint;
typedef unsigned int GLenum;
typedef int GLint;
typedef float GLfloat;

enum {
    GL_NO_ERROR, GL_VERTEX_SHADER, GL_FRAGMENT_SHADER, GL_COMPILE_STATUS, GL_LINK_STATUS,
    GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
    GL_TEXTURE_MAG_FILTER, GL_NEAREST, GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE,
    GL_TRIANGLE_STRIP, GL_UNPACK_ROW_LENGTH, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE,
    GL_BGRA, GL_BLEND, GL_COLOR_BUFFER_BIT
};

static inline void ignore_gl_call(GLenum argument, ...)
{
    (void)argument;
}

#define glShaderSource ignore_gl_call
#define glCompileShader ignore_gl_call
#define glDeleteShader ignore_gl_call
#define glAttachShader ignore_gl_call
#define glLinkProgram ignore_gl_call
#define glDeleteProgram ignore_gl_call
#define glBindVertexArray ignore_gl_call
#define glUseProgram ignore_gl_call
#define glUniform1i ignore_gl_call
#define glViewport ignore_gl_call
#define glClearColor ignore_gl_call
#define glBlendFunc ignore_gl_call
#define glBindTexture ignore_gl_call
#define glTexParameteri ignore_gl_call
#define glUniform4f ignore_gl_call
#define glDrawArrays ignore_gl_call
#define glPixelStorei ignore_gl_call
#define glTexImage2D ignore_gl_call
#define glTexSubImage2D ignore_gl_call
#define glEnable ignore_gl_call
#define glDisable ignore_gl_call
#define glDeleteTextures ignore_gl_call
#define glClear ignore_gl_call

static inline GLuint glCreateShader(GLenum stage) { return stage; }
static inline GLuint glCreateProgram(void) { return 1; }
static inline GLenum glGetError(void) { return GL_NO_ERROR; }

static inline void glGetShaderiv(GLuint shader, GLenum parameter, GLint *value)
{
    (void)shader;
    (void)parameter;
    *value = 1;
}

#define glGetProgramiv glGetShaderiv

static inline void glGenVertexArrays(GLint count, GLuint *arrays)
{
    for (GLint index = 0; index < count; ++index)
        arrays[index] = 1;
}

#define glGenTextures glGenVertexArrays

static inline GLint glGetUniformLocation(GLuint program, const char *name)
{
    (void)program;
    (void)name;
    return 0;
}

#endif
