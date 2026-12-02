#include "ui/gl_object.hpp"

#include <epoxy/gl.h>

namespace radio::ui {

void GlObject::generate() {
  reset();
  GLuint id = 0;
  switch (kind_) {
    case Kind::Buffer:
      glGenBuffers(1, &id);
      break;
    case Kind::VertexArray:
      glGenVertexArrays(1, &id);
      break;
    case Kind::Texture:
      glGenTextures(1, &id);
      break;
    case Kind::Program:
      break;  // programs are created by glCreateProgram and adopted
  }
  id_ = id;
}

void GlObject::adopt(unsigned id) {
  reset();
  id_ = id;
}

void GlObject::reset() {
  if (id_ == 0) {
    return;
  }
  GLuint id = id_;
  switch (kind_) {
    case Kind::Buffer:
      glDeleteBuffers(1, &id);
      break;
    case Kind::VertexArray:
      glDeleteVertexArrays(1, &id);
      break;
    case Kind::Texture:
      glDeleteTextures(1, &id);
      break;
    case Kind::Program:
      glDeleteProgram(id);
      break;
  }
  id_ = 0;
}

ScopedGlShader::~ScopedGlShader() {
  if (id_ != 0) {
    glDeleteShader(id_);
  }
}

}  // namespace radio::ui
