#pragma once

namespace radio::ui {

// Owns one OpenGL object name: a buffer, vertex array, texture or program.
//
// GL names belong to a context, and no context is current in a destructor,
// so this never deletes on its own:
//   reset()  deletes the object; the owning context must be current.
//   forget() drops the name without a GL call, for a context that is gone
//            (its objects went with it).
// The holder converts to the raw name so it can be passed straight to GL.
class GlObject {
 public:
  enum class Kind { Buffer, VertexArray, Texture, Program };

  explicit GlObject(Kind kind) : kind_(kind) {}
  GlObject(const GlObject&) = delete;
  GlObject& operator=(const GlObject&) = delete;
  ~GlObject() = default;

  operator unsigned() const { return id_; }
  unsigned get() const { return id_; }

  // Creates a fresh buffer, vertex array or texture, deleting any held one.
  // Programs come from adopt().
  void generate();
  // Takes ownership of an existing name, deleting any held one.
  void adopt(unsigned id);
  void reset();
  void forget() { id_ = 0; }

 private:
  Kind kind_;
  unsigned id_ = 0;
};

// Deletes a shader object when it goes out of scope. Only for use while the
// context that created it stays current (e.g. inside a realize handler).
class ScopedGlShader {
 public:
  explicit ScopedGlShader(unsigned id) : id_(id) {}
  ScopedGlShader(const ScopedGlShader&) = delete;
  ScopedGlShader& operator=(const ScopedGlShader&) = delete;
  ~ScopedGlShader();

  operator unsigned() const { return id_; }

 private:
  unsigned id_ = 0;
};

}  // namespace radio::ui
