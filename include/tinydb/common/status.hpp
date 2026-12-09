#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace tinydb {

enum class ErrorCode : uint8_t {
    IOError,
    CorruptPage,
    OutOfMemory,
    KeyNotFound,
    DuplicateKey,
    SyntaxError,
    SemanticError,
    ConstraintViolation,
    TxAborted,
    Deadlock,
    SerializationFailure,
    InvalidArgument,
    PermissionDenied,
};

struct Error {
    ErrorCode code{ErrorCode::InvalidArgument};
    std::string message;
};

template <typename T>
using Result = std::expected<T, Error>;

[[nodiscard]] inline std::unexpected<Error> make_error(ErrorCode code, std::string message)
{
    return std::unexpected<Error>(Error{code, std::move(message)});
}

[[nodiscard]] constexpr std::string_view error_code_to_string(ErrorCode code) noexcept
{
    switch (code) {
    case ErrorCode::IOError:
        return "IOError";
    case ErrorCode::CorruptPage:
        return "CorruptPage";
    case ErrorCode::OutOfMemory:
        return "OutOfMemory";
    case ErrorCode::KeyNotFound:
        return "KeyNotFound";
    case ErrorCode::DuplicateKey:
        return "DuplicateKey";
    case ErrorCode::SyntaxError:
        return "SyntaxError";
    case ErrorCode::SemanticError:
        return "SemanticError";
    case ErrorCode::ConstraintViolation:
        return "ConstraintViolation";
    case ErrorCode::TxAborted:
        return "TxAborted";
    case ErrorCode::Deadlock:
        return "Deadlock";
    case ErrorCode::SerializationFailure:
        return "SerializationFailure";
    case ErrorCode::InvalidArgument:
        return "InvalidArgument";
    case ErrorCode::PermissionDenied:
        return "PermissionDenied";
    }
    return "UnknownError";
}

} // namespace tinydb
