#pragma once

#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "Epub/htmlEntities.h"

/**
 * Zero-DOM, low-RAM streaming HTML5/XHTML tokenizer designed to replace expat
 * in ChapterHtmlSlimParser on RAM-constrained MCUs (ESP32-C3, 320 KB SRAM).
 *
 * Advantages over expat:
 *  - ~2 KB working state vs ~20-28 KB expat parser heap.
 *  - Never aborts a chapter on malformed HTML (unclosed <p>/<br>/<img>, bare '&',
 *    unquoted attributes, mismatched closing tags).
 *  - Native HTML entity decoding (named via htmlEntities.h + decimal/hex numeric).
 *  - Balanced open-tag stack guarantees start/end callbacks stay paired.
 *  - Tracks exact byte offset of each opening tag (for table lookahead).
 */
class FastHtmlTokenizer {
 public:
  using StartElementCb = void (*)(void* userData, const char* name, const char** atts);
  using EndElementCb = void (*)(void* userData, const char* name);
  using CharDataCb = void (*)(void* userData, const char* s, int len);

  FastHtmlTokenizer(void* userData, StartElementCb onStart, EndElementCb onEnd, CharDataCb onText)
      : userData_(userData), onStart_(onStart), onEnd_(onEnd), onText_(onText) {
    tagName_.reserve(32);
    attrName_.reserve(32);
    attrVal_.reserve(128);
    attrStorage_.reserve(256);
    attrOffsets_.reserve(16);
    attrPtrs_.reserve(17);
    openStack_.reserve(32);
  }

  void stop() { stopped_ = true; }
  bool isStopped() const { return stopped_; }
  size_t currentByteIndex() const { return currentTagStartOffset_; }

  void feed(const char* data, size_t len) {
    size_t i = 0;
    while (i < len && !stopped_) {
      if (state_ == State::TEXT) {
        // Fast-scan plain text until '<' or '&'
        const size_t start = i;
        while (i < len && data[i] != '<' && data[i] != '&') {
          ++i;
        }
        if (i > start) {
          emitText(data + start, i - start);
          if (stopped_) return;
        }
        if (i < len) {
          const char ch = data[i];
          if (ch == '<') {
            currentTagStartOffset_ = totalBytes_ + i;
            state_ = State::TAG_OPEN;
          } else {
            entityLen_ = 0;
            entityBuf_[entityLen_++] = '&';
            state_ = State::ENTITY;
          }
          ++i;
        }
        continue;
      }

      const char ch = data[i];
      const size_t absPos = totalBytes_ + i;
      ++i;

      switch (state_) {
        case State::TEXT:
          break;

        case State::ENTITY:
          if (ch == ';') {
            if (entityLen_ < sizeof(entityBuf_) - 1) {
              entityBuf_[entityLen_++] = ';';
              entityBuf_[entityLen_] = '\0';
            }
            emitDecodedEntity(entityBuf_, entityLen_, /*inAttr=*/false);
            state_ = State::TEXT;
          } else if (entityLen_ < sizeof(entityBuf_) - 2 &&
                     (std::isalnum(static_cast<unsigned char>(ch)) || ch == '#')) {
            entityBuf_[entityLen_++] = ch;
          } else {
            // Bare '&' (e.g. "AT&T" or "A & B") — emit literally and reprocess ch
            emitText(entityBuf_, entityLen_);
            state_ = State::TEXT;
            if (!stopped_) {
              --i;  // reprocess ch in TEXT state
            }
          }
          break;

        case State::TAG_OPEN:
          if (ch == '/') {
            tagName_.clear();
            state_ = State::END_TAG_NAME;
          } else if (ch == '!') {
            bangBufLen_ = 0;
            state_ = State::BANG_START;
          } else if (ch == '?') {
            prevChar_ = 0;
            state_ = State::PROC_INSTR;
          } else if (std::isalpha(static_cast<unsigned char>(ch)) || ch == '_') {
            tagName_.clear();
            tagName_.push_back(toLowerAscii(ch));
            clearAttrs();
            selfClosing_ = false;
            state_ = State::START_TAG_NAME;
          } else {
            // Stray '<' in text (e.g. "x < 5")
            emitText("<", 1);
            state_ = State::TEXT;
            if (!stopped_) --i;
          }
          break;

        case State::BANG_START:
          if (ch == '>') {
            state_ = State::TEXT;
          } else if (bangBufLen_ < sizeof(bangBuf_)) {
            bangBuf_[bangBufLen_++] = ch;
            if (bangBufLen_ == 2 && bangBuf_[0] == '-' && bangBuf_[1] == '-') {
              dashCount_ = 0;
              state_ = State::COMMENT;
            } else if (bangBufLen_ == 7 && std::memcmp(bangBuf_, "[CDATA[", 7) == 0) {
              bracketCount_ = 0;
              state_ = State::CDATA;
            } else if (bangBufLen_ == 7 || (bangBufLen_ == 1 && ch != '-' && ch != '[')) {
              state_ = State::DOCTYPE;
            }
          } else {
            state_ = State::DOCTYPE;
          }
          break;

        case State::COMMENT:
          if (ch == '-') {
            if (dashCount_ < 2) ++dashCount_;
          } else if (ch == '>' && dashCount_ >= 2) {
            state_ = State::TEXT;
          } else {
            dashCount_ = 0;
          }
          break;

        case State::CDATA:
          if (ch == ']') {
            if (bracketCount_ < 2) {
              ++bracketCount_;
            } else {
              emitText("]", 1);
            }
          } else if (ch == '>' && bracketCount_ == 2) {
            bracketCount_ = 0;
            state_ = State::TEXT;
          } else {
            if (bracketCount_ > 0) {
              emitText("]]", bracketCount_);
              bracketCount_ = 0;
            }
            emitText(&ch, 1);
          }
          break;

        case State::DOCTYPE:
          if (ch == '>') state_ = State::TEXT;
          break;

        case State::PROC_INSTR:
          if (prevChar_ == '?' && ch == '>') {
            state_ = State::TEXT;
          }
          prevChar_ = ch;
          break;

        case State::START_TAG_NAME:
          if (ch == '>') {
            finishStartTag();
          } else if (ch == '/') {
            selfClosing_ = true;
            state_ = State::SELF_CLOSING;
          } else if (isSpace(ch)) {
            state_ = State::BEFORE_ATTR_NAME;
          } else if (tagName_.size() < 64) {
            tagName_.push_back(toLowerAscii(ch));
          }
          break;

        case State::BEFORE_ATTR_NAME:
          if (ch == '>') {
            finishStartTag();
          } else if (ch == '/') {
            selfClosing_ = true;
            state_ = State::SELF_CLOSING;
          } else if (!isSpace(ch)) {
            attrName_.clear();
            attrVal_.clear();
            attrName_.push_back(toLowerAscii(ch));
            state_ = State::ATTR_NAME;
          }
          break;

        case State::ATTR_NAME:
          if (ch == '=') {
            state_ = State::BEFORE_ATTR_VAL;
          } else if (isSpace(ch)) {
            state_ = State::AFTER_ATTR_NAME;
          } else if (ch == '>') {
            pushAttr();
            finishStartTag();
          } else if (ch == '/') {
            pushAttr();
            selfClosing_ = true;
            state_ = State::SELF_CLOSING;
          } else if (attrName_.size() < 64) {
            attrName_.push_back(toLowerAscii(ch));
          }
          break;

        case State::AFTER_ATTR_NAME:
          if (ch == '=') {
            state_ = State::BEFORE_ATTR_VAL;
          } else if (ch == '>') {
            pushAttr();
            finishStartTag();
          } else if (ch == '/') {
            pushAttr();
            selfClosing_ = true;
            state_ = State::SELF_CLOSING;
          } else if (!isSpace(ch)) {
            pushAttr();
            attrName_.clear();
            attrVal_.clear();
            attrName_.push_back(toLowerAscii(ch));
            state_ = State::ATTR_NAME;
          }
          break;

        case State::BEFORE_ATTR_VAL:
          if (ch == '"' || ch == '\'') {
            quoteChar_ = ch;
            state_ = State::ATTR_VAL_QUOTED;
          } else if (ch == '>') {
            pushAttr();
            finishStartTag();
          } else if (!isSpace(ch)) {
            if (ch == '&') {
              entityLen_ = 0;
              entityBuf_[entityLen_++] = '&';
              returnState_ = State::ATTR_VAL_UNQUOTED;
              state_ = State::ATTR_ENTITY;
            } else {
              attrVal_.push_back(ch);
              state_ = State::ATTR_VAL_UNQUOTED;
            }
          }
          break;

        case State::ATTR_VAL_QUOTED:
          if (ch == quoteChar_) {
            pushAttr();
            state_ = State::BEFORE_ATTR_NAME;
          } else if (ch == '&') {
            entityLen_ = 0;
            entityBuf_[entityLen_++] = '&';
            returnState_ = State::ATTR_VAL_QUOTED;
            state_ = State::ATTR_ENTITY;
          } else if (attrVal_.size() < 2048) {
            attrVal_.push_back(ch);
          }
          break;

        case State::ATTR_VAL_UNQUOTED:
          if (isSpace(ch)) {
            pushAttr();
            state_ = State::BEFORE_ATTR_NAME;
          } else if (ch == '>') {
            pushAttr();
            finishStartTag();
          } else if (ch == '&') {
            entityLen_ = 0;
            entityBuf_[entityLen_++] = '&';
            returnState_ = State::ATTR_VAL_UNQUOTED;
            state_ = State::ATTR_ENTITY;
          } else if (attrVal_.size() < 2048) {
            attrVal_.push_back(ch);
          }
          break;

        case State::ATTR_ENTITY:
          if (ch == ';') {
            if (entityLen_ < sizeof(entityBuf_) - 1) {
              entityBuf_[entityLen_++] = ';';
              entityBuf_[entityLen_] = '\0';
            }
            emitDecodedEntity(entityBuf_, entityLen_, /*inAttr=*/true);
            state_ = returnState_;
          } else if (entityLen_ < sizeof(entityBuf_) - 2 &&
                     (std::isalnum(static_cast<unsigned char>(ch)) || ch == '#')) {
            entityBuf_[entityLen_++] = ch;
          } else {
            if (attrVal_.size() + entityLen_ < 2048) {
              attrVal_.append(entityBuf_, entityLen_);
            }
            state_ = returnState_;
            --i;  // reprocess ch
          }
          break;

        case State::SELF_CLOSING:
          if (ch == '>') {
            finishStartTag();
          } else {
            selfClosing_ = false;
            state_ = State::BEFORE_ATTR_NAME;
            --i;
          }
          break;

        case State::END_TAG_NAME:
          if (ch == '>') {
            finishEndTag();
          } else if (isSpace(ch)) {
            state_ = State::END_TAG_SKIP;
          } else if (tagName_.size() < 64) {
            tagName_.push_back(toLowerAscii(ch));
          }
          break;

        case State::END_TAG_SKIP:
          if (ch == '>') {
            finishEndTag();
          }
          break;

        case State::RAW_TEXT:
          // Inside <script> or <style>: scan until matching </script> or </style>
          if (ch == '<') {
            rawCloseBuf_.clear();
            rawCloseBuf_.push_back('<');
            state_ = State::RAW_TEXT_CLOSE;
          }
          break;

        case State::RAW_TEXT_CLOSE:
          if (rawCloseBuf_.size() == 1) {
            if (ch == '/') {
              rawCloseBuf_.push_back('/');
            } else {
              state_ = State::RAW_TEXT;
              --i;
            }
          } else if (ch == '>') {
            // Check if rawCloseBuf_ is "</" + rawEndTag_ (ignoring trailing spaces)
            std::string candidate = rawCloseBuf_.substr(2);
            while (!candidate.empty() && isSpace(candidate.back())) candidate.pop_back();
            if (candidate == rawEndTag_) {
              tagName_ = rawEndTag_;
              finishEndTag();
              state_ = State::TEXT;
            } else {
              state_ = State::RAW_TEXT;
            }
          } else if (rawCloseBuf_.size() < 16) {
            rawCloseBuf_.push_back(toLowerAscii(ch));
          } else {
            state_ = State::RAW_TEXT;
          }
          break;
      }
      (void)absPos;
    }
    totalBytes_ += len;
  }

  void finish() {
    if (stopped_) return;
    if (state_ == State::ENTITY && entityLen_ > 0) {
      emitText(entityBuf_, entityLen_);
      entityLen_ = 0;
    }
    state_ = State::TEXT;
    while (!openStack_.empty() && !stopped_) {
      std::string name = std::move(openStack_.back());
      openStack_.pop_back();
      if (onEnd_) onEnd_(userData_, name.c_str());
    }
  }

 private:
  enum class State : uint8_t {
    TEXT,
    ENTITY,
    TAG_OPEN,
    BANG_START,
    COMMENT,
    CDATA,
    DOCTYPE,
    PROC_INSTR,
    START_TAG_NAME,
    BEFORE_ATTR_NAME,
    ATTR_NAME,
    AFTER_ATTR_NAME,
    BEFORE_ATTR_VAL,
    ATTR_VAL_QUOTED,
    ATTR_VAL_UNQUOTED,
    ATTR_ENTITY,
    SELF_CLOSING,
    END_TAG_NAME,
    END_TAG_SKIP,
    RAW_TEXT,
    RAW_TEXT_CLOSE,
  };

  void* userData_;
  StartElementCb onStart_;
  EndElementCb onEnd_;
  CharDataCb onText_;

  State state_ = State::TEXT;
  State returnState_ = State::TEXT;
  bool stopped_ = false;
  bool selfClosing_ = false;
  char quoteChar_ = '"';
  char prevChar_ = 0;
  uint8_t dashCount_ = 0;
  uint8_t bracketCount_ = 0;
  char bangBuf_[8] = {};
  uint8_t bangBufLen_ = 0;
  char entityBuf_[20] = {};
  uint8_t entityLen_ = 0;

  size_t totalBytes_ = 0;
  size_t currentTagStartOffset_ = 0;

  std::string tagName_;
  std::string attrName_;
  std::string attrVal_;
  std::string attrStorage_;
  std::vector<size_t> attrOffsets_;
  std::vector<const char*> attrPtrs_;
  std::vector<std::string> openStack_;
  std::string rawEndTag_;
  std::string rawCloseBuf_;

  static bool isSpace(const char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
  static char toLowerAscii(const char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; }

  static bool isVoidTag(const std::string& name) {
    return name == "br" || name == "img" || name == "hr" || name == "meta" || name == "link" || name == "image" ||
           name == "input" || name == "col" || name == "area" || name == "base" || name == "embed" ||
           name == "param" || name == "source" || name == "track" || name == "wbr";
  }

  void clearAttrs() {
    attrStorage_.clear();
    attrOffsets_.clear();
    attrPtrs_.clear();
  }

  void pushAttr() {
    if (attrName_.empty() || attrOffsets_.size() >= 64) return;
    attrOffsets_.push_back(attrStorage_.size());
    attrStorage_.append(attrName_);
    attrStorage_.push_back('\0');
    attrOffsets_.push_back(attrStorage_.size());
    attrStorage_.append(attrVal_);
    attrStorage_.push_back('\0');
  }

  void emitText(const char* s, const size_t len) {
    if (len == 0 || !onText_ || stopped_) return;
    onText_(userData_, s, static_cast<int>(len));
  }

  static size_t encodeUtf8(const uint32_t cp, char out[4]) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    if (cp < 0x80) {
      out[0] = static_cast<char>(cp);
      return 1;
    }
    if (cp < 0x800) {
      out[0] = static_cast<char>(0xC0 | (cp >> 6));
      out[1] = static_cast<char>(0x80 | (cp & 0x3F));
      return 2;
    }
    if (cp < 0x10000) {
      out[0] = static_cast<char>(0xE0 | (cp >> 12));
      out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out[2] = static_cast<char>(0x80 | (cp & 0x3F));
      return 3;
    }
    out[0] = static_cast<char>(0xF0 | (cp >> 18));
    out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out[3] = static_cast<char>(0x80 | (cp & 0x3F));
    return 4;
  }

  void emitDecodedEntity(const char* ent, const size_t len, const bool inAttr) {
    const char* decoded = nullptr;
    char utf8[4];
    size_t utf8Len = 0;

    if (len >= 4 && ent[1] == '#') {
      uint32_t cp = 0;
      bool valid = false;
      if (ent[2] == 'x' || ent[2] == 'X') {
        for (size_t k = 3; k + 1 < len; ++k) {
          const char c = ent[k];
          int d = -1;
          if (c >= '0' && c <= '9') d = c - '0';
          else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
          else if (c >= 'A' && c <= 'F') d = 10 + (c - 'A');
          else { valid = false; break; }
          cp = (cp << 4) | static_cast<uint32_t>(d);
          valid = true;
        }
      } else {
        for (size_t k = 2; k + 1 < len; ++k) {
          if (ent[k] < '0' || ent[k] > '9') { valid = false; break; }
          cp = cp * 10 + static_cast<uint32_t>(ent[k] - '0');
          valid = true;
        }
      }
      if (valid) {
        utf8Len = encodeUtf8(cp, utf8);
      }
    } else if (len == 5 && std::memcmp(ent, "&amp;", 5) == 0) {
      decoded = "&";
    } else if (len == 4 && std::memcmp(ent, "&lt;", 4) == 0) {
      decoded = "<";
    } else if (len == 4 && std::memcmp(ent, "&gt;", 4) == 0) {
      decoded = ">";
    } else if (len == 6 && std::memcmp(ent, "&quot;", 6) == 0) {
      decoded = "\"";
    } else if (len == 6 && std::memcmp(ent, "&apos;", 6) == 0) {
      decoded = "'";
    } else {
      decoded = lookupHtmlEntity(ent, len);
    }

    if (inAttr) {
      if (utf8Len > 0 && attrVal_.size() + utf8Len < 2048) {
        attrVal_.append(utf8, utf8Len);
      } else if (decoded) {
        const size_t dlen = std::strlen(decoded);
        if (attrVal_.size() + dlen < 2048) attrVal_.append(decoded, dlen);
      } else if (attrVal_.size() + len < 2048) {
        attrVal_.append(ent, len);
      }
    } else {
      if (utf8Len > 0) {
        emitText(utf8, utf8Len);
      } else if (decoded) {
        emitText(decoded, std::strlen(decoded));
      } else {
        emitText(ent, len);
      }
    }
  }

  void finishStartTag() {
    attrPtrs_.clear();
    for (const size_t off : attrOffsets_) {
      attrPtrs_.push_back(attrStorage_.c_str() + off);
    }
    attrPtrs_.push_back(nullptr);

    const bool voidOrSelf = selfClosing_ || isVoidTag(tagName_);
    const std::string nameCopy = tagName_;
    state_ = State::TEXT;

    if (onStart_ && !stopped_) {
      onStart_(userData_, nameCopy.c_str(), attrPtrs_.data());
    }
    if (stopped_) return;

    if (voidOrSelf) {
      if (onEnd_) onEnd_(userData_, nameCopy.c_str());
    } else {
      if (openStack_.size() < 128) {
        openStack_.push_back(nameCopy);
      }
      if (nameCopy == "script" || nameCopy == "style") {
        rawEndTag_ = nameCopy;
        state_ = State::RAW_TEXT;
      }
    }
  }

  void finishEndTag() {
    state_ = State::TEXT;
    if (tagName_.empty() || isVoidTag(tagName_)) return;

    // Search open stack (up to 16 levels deep) to keep start/end balanced even on malformed HTML.
    const size_t n = openStack_.size();
    const size_t floorIdx = n > 16 ? n - 16 : 0;
    size_t matchIdx = n;
    for (size_t k = n; k > floorIdx; --k) {
      if (openStack_[k - 1] == tagName_) {
        matchIdx = k - 1;
        break;
      }
    }
    if (matchIdx == n) {
      // Stray closing tag with no matching opener — ignore safely.
      return;
    }
    while (openStack_.size() > matchIdx && !stopped_) {
      std::string closing = std::move(openStack_.back());
      openStack_.pop_back();
      if (onEnd_) onEnd_(userData_, closing.c_str());
    }
  }
};
