#include "../parser.hh"
#include "../../error/debugger.hh"
#include <stdexcept>
#include <limits>
#include <set>
#include <cmath>

using namespace LM::Frontend;
using namespace LM::Error;

std::shared_ptr<LM::Frontend::AST::Expression> Parser::expression() {
    return assignment();
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::assignment() {
    auto expr = logicalOr();

    if (match({TokenType::EQUAL, TokenType::PLUS_EQUAL, TokenType::MINUS_EQUAL, 
               TokenType::STAR_EQUAL, TokenType::SLASH_EQUAL, TokenType::MODULUS_EQUAL,
               TokenType::AMPERSAND_EQUAL, TokenType::PIPE_EQUAL, TokenType::CARET_EQUAL,
               TokenType::LESS_LESS_EQUAL, TokenType::GREATER_GREATER_EQUAL})) {
        Token op = previous();
        size_t valueStart = peek().start;
        auto value = assignment();
        size_t valueEnd = previous().end;

        if (auto varExpr = std::dynamic_pointer_cast<LM::Frontend::AST::VariableExpr>(expr)) {
            auto assignExpr = std::make_shared<LM::Frontend::AST::AssignExpr>();
            assignExpr->line = op.line;
            assignExpr->name = varExpr->name;
            assignExpr->op = op.type;
            assignExpr->value = value;
            assignExpr->valueStart = valueStart;
            assignExpr->valueEnd = valueEnd;
            return assignExpr;
        } else if (auto memberExpr = std::dynamic_pointer_cast<LM::Frontend::AST::MemberExpr>(expr)) {
            auto setExpr = std::make_shared<LM::Frontend::AST::AssignExpr>();
            setExpr->line = op.line;
            setExpr->object = memberExpr->object;
            setExpr->member = memberExpr->name;
            setExpr->op = op.type;
            setExpr->value = value;
            setExpr->valueStart = valueStart;
            setExpr->valueEnd = valueEnd;
            return setExpr;
        } else if (auto indexExpr = std::dynamic_pointer_cast<LM::Frontend::AST::IndexExpr>(expr)) {
            auto subscriptSetExpr = std::make_shared<LM::Frontend::AST::AssignExpr>();
            subscriptSetExpr->line = op.line;
            subscriptSetExpr->object = indexExpr->object;
            subscriptSetExpr->index = indexExpr->index;
            subscriptSetExpr->op = op.type;
            subscriptSetExpr->value = value;
            subscriptSetExpr->valueStart = valueStart;
            subscriptSetExpr->valueEnd = valueEnd;
            return subscriptSetExpr;
        }

        error("Invalid assignment target.");
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::logicalOr() {
    auto expr = logicalAnd();

    while (match({TokenType::OR})) {
        Token op = previous();
        auto right = logicalAnd();
        
        auto logicalExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        logicalExpr->line = op.line;
        logicalExpr->left = expr;
        logicalExpr->op = op.type;
        logicalExpr->right = right;
        expr = logicalExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::logicalAnd() {
    auto expr = equality();

    while (match({TokenType::AND})) {
        Token op = previous();
        auto right = equality();

        auto logicalExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        logicalExpr->line = op.line;
        logicalExpr->left = expr;
        logicalExpr->op = op.type;
        logicalExpr->right = right;
        expr = logicalExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::equality() {
    auto expr = bitwiseOr();

    while (match({TokenType::BANG_EQUAL, TokenType::EQUAL_EQUAL})) {
        auto op = previous();
        auto right = bitwiseOr();

        auto binaryExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        binaryExpr->line = op.line;
        binaryExpr->left = expr;
        binaryExpr->op = op.type;
        binaryExpr->right = right;

        if (cstMode && config.detailedExpressionNodes) {
            auto binaryCSTNode = std::make_unique<CST::Node>(CST::NodeKind::BINARY_EXPR);
            binaryCSTNode->setDescription("equality expression");
            auto cstGuard = CSTContextGuard(this, binaryCSTNode.get());
            binaryCSTNode->addToken(op);
            attachTriviaFromToken(op);
            binaryCSTNode->setSourceSpan(op.start, op.end);
            addChildToCurrentContext(std::move(binaryCSTNode));
        }

        expr = binaryExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::bitwiseOr() {
    auto expr = bitwiseXor();

    while (match({TokenType::PIPE})) {
        auto op = previous();
        auto right = bitwiseXor();
        auto binaryExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        binaryExpr->line = op.line;
        binaryExpr->left = expr;
        binaryExpr->op = op.type;
        binaryExpr->right = right;
        expr = binaryExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::bitwiseXor() {
    auto expr = bitwiseAnd();

    while (match({TokenType::CARET})) {
        auto op = previous();
        auto right = bitwiseAnd();
        auto binaryExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        binaryExpr->line = op.line;
        binaryExpr->left = expr;
        binaryExpr->op = op.type;
        binaryExpr->right = right;
        expr = binaryExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::bitwiseAnd() {
    // Per language.md §2026-06-19 note: bitwise operators bind looser than comparison
    // and tighter than equality. So bitwise_and calls bitwise_shift as its operand.
    auto expr = bitwiseShift();

    while (match({TokenType::AMPERSAND})) {
        auto op = previous();
        auto right = bitwiseShift();
        auto binaryExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        binaryExpr->line = op.line;
        binaryExpr->left = expr;
        binaryExpr->op = op.type;
        binaryExpr->right = right;
        expr = binaryExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::bitwiseShift() {
    // Per language.md §2026-06-19 note: shift binds looser than comparison
    // (and tighter than the other bitwise ops). So shift calls comparison as operand.
    auto expr = comparison();

    while (match({TokenType::LESS_LESS, TokenType::GREATER_GREATER})) {
        auto op = previous();
        auto right = comparison();
        auto binaryExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        binaryExpr->line = op.line;
        binaryExpr->left = expr;
        binaryExpr->op = op.type;
        binaryExpr->right = right;
        expr = binaryExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::comparison() {
    // Comparison binds tighter than bitwise (per language.md §2026-06-19 note),
    // so comparison calls term() as its operand.
    auto expr = term();

    if (match({TokenType::RANGE})) {
        auto rangeExpr = std::make_shared<LM::Frontend::AST::RangeExpr>();
        rangeExpr->line = previous().line;
        rangeExpr->start = expr;
        rangeExpr->end = term();
        if (match({TokenType::RANGE})) {
            rangeExpr->step = term();
        } else {
            rangeExpr->step = nullptr;
        }
        rangeExpr->inclusive = true;
        
        if (cstMode && config.detailedExpressionNodes) {
            auto rangeCSTNode = std::make_unique<CST::Node>(CST::NodeKind::RANGE_EXPR);
            rangeCSTNode->setDescription("range expression");
            auto cstGuard = CSTContextGuard(this, rangeCSTNode.get());
            Token rangeToken = previous();
            rangeCSTNode->addToken(rangeToken);
            attachTriviaFromToken(rangeToken);
            rangeCSTNode->setSourceSpan(rangeToken.start, rangeToken.end);
            addChildToCurrentContext(std::move(rangeCSTNode));
        }
        
        return rangeExpr;
    }

    while (match({TokenType::GREATER, TokenType::GREATER_EQUAL, TokenType::LESS, TokenType::LESS_EQUAL, TokenType::AS, TokenType::IN})) {
        auto op = previous();

        if (op.type == TokenType::AS) {
            auto targetType = parseTypeAnnotation();
            auto castExpr = createNodeWithContext<LM::Frontend::AST::CastExpr>();
            castExpr->line = op.line;
            castExpr->expression = expr;
            castExpr->targetType = targetType;
            expr = castExpr;
            continue;
        }

        auto right = term();

        auto binaryExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        binaryExpr->line = op.line;
        binaryExpr->left = expr;
        binaryExpr->op = op.type;
        binaryExpr->right = right;

        if (cstMode && config.detailedExpressionNodes) {
            auto binaryCSTNode = std::make_unique<CST::Node>(CST::NodeKind::BINARY_EXPR);
            binaryCSTNode->setDescription("comparison expression");
            auto cstGuard = CSTContextGuard(this, binaryCSTNode.get());
            binaryCSTNode->addToken(op);
            attachTriviaFromToken(op);
            binaryCSTNode->setSourceSpan(op.start, op.end);
            addChildToCurrentContext(std::move(binaryCSTNode));
        }

        expr = binaryExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::term() {
    auto expr = factor();

    while (match({TokenType::MINUS, TokenType::PLUS})) {
        auto op = previous();
        auto right = factor();

        auto binaryExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        binaryExpr->line = op.line;
        binaryExpr->left = expr;
        binaryExpr->op = op.type;
        binaryExpr->right = right;

        if (cstMode && config.detailedExpressionNodes) {
            auto binaryCSTNode = std::make_unique<CST::Node>(CST::NodeKind::BINARY_EXPR);
            binaryCSTNode->setDescription("arithmetic term expression");
            auto cstGuard = CSTContextGuard(this, binaryCSTNode.get());
            binaryCSTNode->addToken(op);
            attachTriviaFromToken(op);
            binaryCSTNode->setSourceSpan(op.start, op.end);
            addChildToCurrentContext(std::move(binaryCSTNode));
        }

        expr = binaryExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::factor() {
    auto expr = unary();

    while (match({TokenType::SLASH, TokenType::STAR, TokenType::MODULUS})) {
        auto op = previous();
        auto right = unary();

        auto binaryExpr = std::make_shared<LM::Frontend::AST::BinaryExpr>();
        binaryExpr->line = op.line;
        binaryExpr->left = expr;
        binaryExpr->op = op.type;
        binaryExpr->right = right;

        if (cstMode && config.detailedExpressionNodes) {
            auto binaryCSTNode = std::make_unique<CST::Node>(CST::NodeKind::BINARY_EXPR);
            binaryCSTNode->setDescription("arithmetic factor expression");
            auto cstGuard = CSTContextGuard(this, binaryCSTNode.get());
            binaryCSTNode->addToken(op);
            attachTriviaFromToken(op);
            binaryCSTNode->setSourceSpan(op.start, op.end);
            addChildToCurrentContext(std::move(binaryCSTNode));
        }

        expr = binaryExpr;
    }

    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::power() {
    auto expr = call();
    if (match({TokenType::POWER})) {
        auto op = previous();
        auto right = unary();
        auto binaryExpr = createNodeWithContext<LM::Frontend::AST::BinaryExpr>();
        binaryExpr->line = op.line;
        binaryExpr->left = expr;
        binaryExpr->op = op.type;
        binaryExpr->right = right;
        
        if (cstMode && config.detailedExpressionNodes) {
            auto binaryCSTNode = std::make_unique<CST::Node>(CST::NodeKind::BINARY_EXPR);
            binaryCSTNode->setDescription("power expression");
            auto cstGuard = CSTContextGuard(this, binaryCSTNode.get());
            binaryCSTNode->addToken(op);
            attachTriviaFromToken(op);
            binaryCSTNode->setSourceSpan(op.start, op.end);
            addChildToCurrentContext(std::move(binaryCSTNode));
        } else {
            attachTriviaFromToken(op);
        }
        
        expr = binaryExpr;
    }
    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::unary() {
    if (match({TokenType::BANG, TokenType::TILDE, TokenType::MINUS, TokenType::PLUS, TokenType::NOT})) {
        auto op = previous();
        auto right = (op.type == TokenType::MINUS || op.type == TokenType::PLUS) ? power() : unary();

        auto unaryExpr = std::make_shared<LM::Frontend::AST::UnaryExpr>();
        unaryExpr->line = op.line;
        unaryExpr->op = op.type;
        unaryExpr->right = right;

        if (cstMode && config.detailedExpressionNodes) {
            auto unaryCSTNode = std::make_unique<CST::Node>(CST::NodeKind::UNARY_EXPR);
            unaryCSTNode->setDescription("unary expression");
            auto cstGuard = CSTContextGuard(this, unaryCSTNode.get());
            unaryCSTNode->addToken(op);
            attachTriviaFromToken(op);
            unaryCSTNode->setSourceSpan(op.start, op.end);
            addChildToCurrentContext(std::move(unaryCSTNode));
        }

        return unaryExpr;
    }

    return power();
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::call() {
    auto expr = primary();

    while (true) {
        if (match({TokenType::LEFT_PAREN})) {
            expr = finishCall(expr);
        } else if (match({TokenType::DOT, TokenType::SAFE})) {
            auto dotToken = previous();
            bool isSafe = (dotToken.type == TokenType::SAFE);
            if (check(TokenType::INT_LITERAL) || check(TokenType::FLOAT_LITERAL) || check(TokenType::SCIENTIFIC_LITERAL)) {
                auto numberToken = advance();
                auto indexExpr = std::make_shared<LM::Frontend::AST::IndexExpr>();
                indexExpr->line = numberToken.line;
                indexExpr->object = expr;
                auto indexLiteral = std::make_shared<LM::Frontend::AST::LiteralExpr>();
                indexLiteral->line = numberToken.line;
                indexLiteral->literalType = TokenType::INT_LITERAL;
                try {
                    size_t pos;
                    long long indexValue = std::stoll(numberToken.lexeme, &pos);
                    if (pos != numberToken.lexeme.length()) throw std::invalid_argument("Invalid characters in integer");
                    indexLiteral->value = numberToken.lexeme;
                } catch (const std::exception&) {
                    error("Invalid tuple index: " + numberToken.lexeme);
                    indexLiteral->value = "0";
                }
                indexExpr->index = indexLiteral;
                expr = indexExpr;
            } else {
                Token name;
                if (isIdentifierLike(peek())) {
                    name = advance();
                } else {
                    name = consume(TokenType::IDENTIFIER, "Expected property name after '.'.");
                }
                auto memberExpr = std::make_shared<LM::Frontend::AST::MemberExpr>();
                memberExpr->line = name.line;
                memberExpr->object = expr;
                memberExpr->name = name.lexeme;
                memberExpr->isSafeAccess = isSafe;
                if (cstMode && config.detailedExpressionNodes) {
                    auto memberCSTNode = std::make_unique<CST::Node>(CST::NodeKind::MEMBER_EXPR);
                    memberCSTNode->setDescription("member access expression");
                    auto cstGuard = CSTContextGuard(this, memberCSTNode.get());
                    memberCSTNode->addToken(dotToken);
                    memberCSTNode->addToken(name);
                    attachTriviaFromToken(dotToken);
                    attachTriviaFromToken(name);
                    memberCSTNode->setSourceSpan(dotToken.start, name.end);
                    addChildToCurrentContext(std::move(memberCSTNode));
                }
                expr = memberExpr;
            }
        } else if (match({TokenType::LEFT_BRACKET})) {
            auto leftBracket = previous();
            auto index = expression();
            auto rightBracket = consume(TokenType::RIGHT_BRACKET, "Expected ']' after index.");
            auto indexExpr = std::make_shared<LM::Frontend::AST::IndexExpr>();
            indexExpr->line = rightBracket.line;
            indexExpr->object = expr;
            indexExpr->index = index;
            if (cstMode && config.detailedExpressionNodes) {
                auto indexCSTNode = std::make_unique<CST::Node>(CST::NodeKind::INDEX_EXPR);
                indexCSTNode->setDescription("index access expression");
                auto cstGuard = CSTContextGuard(this, indexCSTNode.get());
                indexCSTNode->addToken(leftBracket);
                indexCSTNode->addToken(rightBracket);
                attachTriviaFromToken(leftBracket);
                attachTriviaFromToken(rightBracket);
                indexCSTNode->setSourceSpan(leftBracket.start, rightBracket.end);
                addChildToCurrentContext(std::move(indexCSTNode));
            }
            expr = indexExpr;
        } else if (match({TokenType::QUESTION})) {
            auto fallibleExpr = std::make_shared<LM::Frontend::AST::FallibleExpr>();
            fallibleExpr->line = previous().line;
            fallibleExpr->expression = expr;
            if (match({TokenType::ELSE})) {
                if (check(TokenType::IDENTIFIER)) fallibleExpr->elseVariable = consume(TokenType::IDENTIFIER, "Expected error variable name.").lexeme;
                fallibleExpr->elseHandler = statement();
            }
            expr = fallibleExpr;
        } else break;
    }
    return expr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::finishCall(std::shared_ptr<LM::Frontend::AST::Expression> callee) {
    std::vector<std::shared_ptr<LM::Frontend::AST::Expression>> arguments;
    std::unordered_map<std::string, std::shared_ptr<LM::Frontend::AST::Expression>> namedArgs;
    std::vector<std::pair<size_t, size_t>> argumentSpans;
    std::unordered_map<std::string, std::pair<size_t, size_t>> namedArgumentSpans;
    std::vector<Token> callTokens;
    Token leftParen = previous();
    if (cstMode && config.detailedExpressionNodes) callTokens.push_back(leftParen);
    if (!check(TokenType::RIGHT_PAREN)) {
        do {
            if (isPrimitiveType(peek().type) || peek().type == TokenType::ANY_TYPE) {
                size_t spanStart = peek().start;
                auto tlit = std::make_shared<LM::Frontend::AST::TypeLiteralExpr>();
                tlit->line = peek().line;
                tlit->annotation = parseTypeAnnotation();
                if (!tlit->annotation) return nullptr;
                arguments.push_back(tlit);
                argumentSpans.push_back({spanStart, previous().end});
            } else if (check(TokenType::IDENTIFIER) && peek().lexeme.length() > 0) {
                Token nameToken = peek(); advance();
                if (match({TokenType::EQUAL})) {
                    Token equalToken = previous();
                    if (cstMode && config.detailedExpressionNodes) { callTokens.push_back(nameToken); callTokens.push_back(equalToken); }
                    size_t spanStart = peek().start;
                    namedArgs[nameToken.lexeme] = expression();
                    namedArgumentSpans[nameToken.lexeme] = {spanStart, previous().end};
                } else { current--; size_t spanStart = peek().start; arguments.push_back(expression()); argumentSpans.push_back({spanStart, previous().end}); }
            } else {
                size_t spanStart = peek().start;
                arguments.push_back(expression());
                argumentSpans.push_back({spanStart, previous().end});
            }
            // If we hit an error, skip to next comma or closing paren
            if (hadError() && !check(TokenType::COMMA) && !check(TokenType::RIGHT_PAREN)) {
                while (!isAtEnd() && peek().type != TokenType::COMMA && peek().type != TokenType::RIGHT_PAREN && peek().type != TokenType::SEMICOLON) {
                    advance();
                }
            }
            if (!match({TokenType::COMMA})) break;
            if (cstMode && config.detailedExpressionNodes) callTokens.push_back(previous());
            if (check(TokenType::RIGHT_PAREN)) break;
        } while (true);
    }
    auto paren = consume(TokenType::RIGHT_PAREN, "Expected ')' after arguments.");
    if (cstMode && config.detailedExpressionNodes) callTokens.push_back(paren);
    auto callExpr = std::make_shared<LM::Frontend::AST::CallExpr>();
    callExpr->line = paren.line; callExpr->callee = callee; callExpr->arguments = arguments; callExpr->namedArgs = namedArgs;
    callExpr->argumentSpans = argumentSpans;
    callExpr->namedArgumentSpans = namedArgumentSpans;
    if (cstMode && config.detailedExpressionNodes) {
        auto callCSTNode = std::make_unique<CST::Node>(CST::NodeKind::CALL_EXPR);
        callCSTNode->setDescription("function call expression");
        auto cstGuard = CSTContextGuard(this, callCSTNode.get());
        for (const auto& token : callTokens) { callCSTNode->addToken(token); attachTriviaFromToken(token); }
        if (!callTokens.empty()) callCSTNode->setSourceSpan(callTokens.front().start, callTokens.back().end);
        addChildToCurrentContext(std::move(callCSTNode));
    }
    return callExpr;
}

std::shared_ptr<LM::Frontend::AST::Expression> Parser::primary() {
    if (match({TokenType::STAGED})) {
        auto stagedExpr = createNodeWithContext<LM::Frontend::AST::StagedExpr>();
        stagedExpr->line = previous().line;
        if (check(TokenType::LEFT_BRACE)) {
            consume(TokenType::LEFT_BRACE, "Expected '{' after 'staged'.");
            stagedExpr->block = block();
        } else {
            stagedExpr->expression = expression();
        }
        return stagedExpr;
    }
    if (match({TokenType::FALSE})) {
        auto literalExpr = createNodeWithContext<LM::Frontend::AST::LiteralExpr>();
        literalExpr->line = previous().line; literalExpr->value = false;
        if (cstMode && config.detailedExpressionNodes) {
            auto literalCSTNode = std::make_unique<CST::Node>(CST::NodeKind::LITERAL_EXPR);
            literalCSTNode->setDescription("boolean literal (false)");
            literalCSTNode->addToken(previous()); attachTriviaFromToken(previous());
            literalCSTNode->setSourceSpan(previous().start, previous().end);
            addChildToCurrentContext(std::move(literalCSTNode));
        } else attachTriviaFromToken(previous());
        return literalExpr;
    }
    if (match({TokenType::TRUE})) {
        auto literalExpr = createNodeWithContext<LM::Frontend::AST::LiteralExpr>();
        literalExpr->line = previous().line; literalExpr->value = true;
        if (cstMode && config.detailedExpressionNodes) {
            auto literalCSTNode = std::make_unique<CST::Node>(CST::NodeKind::LITERAL_EXPR);
            literalCSTNode->setDescription("boolean literal (true)");
            literalCSTNode->addToken(previous()); attachTriviaFromToken(previous());
            literalCSTNode->setSourceSpan(previous().start, previous().end);
            addChildToCurrentContext(std::move(literalCSTNode));
        } else attachTriviaFromToken(previous());
        return literalExpr;
    }
    if (match({TokenType::QUESTION})) {
        auto holeExpr = createNodeWithContext<LM::Frontend::AST::TypedHoleExpr>();
        holeExpr->line = previous().line;
        if (check(TokenType::IDENTIFIER)) {
            holeExpr->name = advance().lexeme;
        } else {
            holeExpr->name = "hole";
        }
        attachTriviaFromToken(previous());
        return holeExpr;
    }
    if (match({TokenType::NIL})) {
        auto literalExpr = createNodeWithContext<LM::Frontend::AST::LiteralExpr>();
        literalExpr->line = previous().line; literalExpr->value = nullptr;
        attachTriviaFromToken(previous()); return literalExpr;
    }
    if (match({TokenType::INT_LITERAL, TokenType::HEX_LITERAL, TokenType::FLOAT_LITERAL, TokenType::SCIENTIFIC_LITERAL})) {
        auto token = previous(); auto literalExpr = createNodeWithContext<LM::Frontend::AST::LiteralExpr>();
        literalExpr->line = token.line; literalExpr->value = token.lexeme; literalExpr->literalType = token.type;
        if (cstMode && config.detailedExpressionNodes) {
            auto literalCSTNode = std::make_unique<CST::Node>(CST::NodeKind::LITERAL_EXPR);
            literalCSTNode->setDescription("number literal");
            literalCSTNode->addToken(token); attachTriviaFromToken(token);
            literalCSTNode->setSourceSpan(token.start, token.end);
            addChildToCurrentContext(std::move(literalCSTNode));
        } else attachTriviaFromToken(token);
        return literalExpr;
    }
    if (match({TokenType::STRING})) {
        auto literalExpr = std::make_shared<LM::Frontend::AST::LiteralExpr>();
        literalExpr->line = previous().line; literalExpr->value = parseStringLiteral(previous().lexeme);
        if (cstMode && config.detailedExpressionNodes) {
            auto literalCSTNode = std::make_unique<CST::Node>(CST::NodeKind::LITERAL_EXPR);
            literalCSTNode->setDescription("string literal");
            literalCSTNode->addToken(previous()); attachTriviaFromToken(previous());
            literalCSTNode->setSourceSpan(previous().start, previous().end);
            addChildToCurrentContext(std::move(literalCSTNode));
        }
        return literalExpr;
    }
    if (match({TokenType::INTERPOLATION_START})) {
        std::string startPart = previous().lexeme;
        if (startPart.size() >= 2 && startPart.front() == '"' && startPart.back() == '"') startPart = startPart.substr(1, startPart.length() - 2);
        auto interpolated = std::make_shared<LM::Frontend::AST::InterpolatedStringExpr>();
        interpolated->line = previous().line; interpolated->addStringPart(startPart);
        interpolated->addExpressionPart(expression());
        consume(TokenType::INTERPOLATION_END, "Expected '}' after interpolation expression.");
        while (check(TokenType::INTERPOLATION_START)) {
            advance(); std::string nextPart = previous().lexeme;
            if (nextPart.size() >= 2 && nextPart.front() == '"' && nextPart.back() == '"') nextPart = nextPart.substr(1, nextPart.length() - 2);
            interpolated->addStringPart(nextPart); interpolated->addExpressionPart(expression());
            consume(TokenType::INTERPOLATION_END, "Expected '}' after interpolation expression.");
        }
        if (check(TokenType::STRING)) { advance(); interpolated->addStringPart(parseStringLiteral(previous().lexeme)); }
        return interpolated;
    }
    // 'this' is no longer a keyword; 'self' is canonical. Both produce a ThisExpr node.
    if (match({TokenType::SELF})) {
        auto thisExpr = std::make_shared<LM::Frontend::AST::ThisExpr>();
        thisExpr->line = previous().line; return thisExpr;
    }
// // //     if (match({TokenType::PRINT})) {
// // //         auto token = previous();
// // //         // Treat 'print' as a variable expression so it can be used in function calls
// // //         auto varExpr = std::make_shared<LM::Frontend::AST::VariableExpr>();
// // //         varExpr->line = token.line; varExpr->name = token.lexeme;
// // //         attachTriviaFromToken(token);
// // //         return varExpr;
// // //     }
    bool parse_as_constructor = false;
    if (isIdentifierLike(peek())) {
        if ((peek().type == TokenType::OK || peek().type == TokenType::ERR) && 
            (current + 1 < scanner.getTokens().size() && scanner.getTokens()[current + 1].type == TokenType::LEFT_PAREN)) {
            parse_as_constructor = true;
        }
    }
    if (isIdentifierLike(peek()) && peek().type != TokenType::FN && peek().type != TokenType::FUNCTION_TYPE && !parse_as_constructor) {
        auto token = advance();
        if (token.lexeme == "type" && check(TokenType::LEFT_BRACE)) {
            // `type { field: T, ... }`: stage-0 type constructor expression, valid inside
            // a staged fn whose return annotation is `type` (folded by the type checker).
            auto tle = std::make_shared<LM::Frontend::AST::TypeLiteralExpr>();
            tle->line = token.line;
            tle->annotation = parseTypeAnnotation();
            if (!tle->annotation) { error("Expected a type after 'type' in type constructor expression."); return nullptr; }
            return tle;
        }
        if (token.lexeme == "self") {
            auto thisExpr = std::make_shared<LM::Frontend::AST::ThisExpr>();
            thisExpr->line = token.line; return thisExpr;
        } else {
            if (check(TokenType::LEFT_BRACE)) {
                auto frameInst = std::make_shared<LM::Frontend::AST::FrameInstantiationExpr>();
                frameInst->line = token.line;
                frameInst->frameName = token.lexeme;
                advance();
                if (!check(TokenType::RIGHT_BRACE)) {
                    do {
                        Token keyToken;
                        if (isIdentifierLike(peek())) keyToken = advance();
                        else keyToken = consume(TokenType::IDENTIFIER, "Expected field name in frame literal.");
                        consume(TokenType::COLON, "Expected ':' after field name.");
                        frameInst->namedArgs[keyToken.lexeme] = expression();
                    } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_BRACE));
                }
                consume(TokenType::RIGHT_BRACE, "Expected '}' after frame literal.");
                return frameInst;
            } else {
                auto varExpr = createNodeWithContext<LM::Frontend::AST::VariableExpr>();
                varExpr->line = token.line; varExpr->name = token.lexeme;
                if (cstMode && config.detailedExpressionNodes) {
                    auto varCSTNode = std::make_unique<CST::Node>(CST::NodeKind::VARIABLE_EXPR);
                    varCSTNode->setDescription("variable reference");
                    varCSTNode->addToken(token); attachTriviaFromToken(token);
                    varCSTNode->setSourceSpan(token.start, token.end);
                    addChildToCurrentContext(std::move(varCSTNode));
                } else attachTriviaFromToken(token);
                return varExpr;
            }
        }
    }
    // 'sleep' is no longer a keyword; it's a regular identifier handled above.
    if (match({TokenType::ERR})) {
        auto errorExpr = std::make_shared<LM::Frontend::AST::ErrorConstructExpr>();
        errorExpr->line = previous().line; consume(TokenType::LEFT_PAREN, "Expected '(' after 'err'.");
        if (check(TokenType::RIGHT_PAREN)) { errorExpr->errorType = "DefaultError"; consume(TokenType::RIGHT_PAREN, "Expected ')' after 'err()'."); return errorExpr; }
        if (!check(TokenType::IDENTIFIER)) { error("Expected error type name."); return nullptr; }
        // Reject bare error names and string literals: require `err(ErrorType(payload))`.
        TokenType nextType = TokenType::EOF_TOKEN;
        if (current + 1 < (int)scanner.getTokens().size()) nextType = scanner.getTokens()[current + 1].type;
        if (nextType != TokenType::LEFT_PAREN) {
            error("Bare error names are not allowed; use 'err(ErrorType(payload))'.");
            return nullptr;
        }
        errorExpr->errorType = advance().lexeme;
        if (match({TokenType::LEFT_PAREN})) {
            if (!check(TokenType::RIGHT_PAREN)) { do { errorExpr->arguments.push_back(expression()); } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN)); }
            consume(TokenType::RIGHT_PAREN, "Expected ')' after error constructor arguments.");
        }
        consume(TokenType::RIGHT_PAREN, "Expected ')' after error construction."); return errorExpr;
    }
    if (match({TokenType::OK})) {
        auto okExpr = std::make_shared<LM::Frontend::AST::OkConstructExpr>();
        okExpr->line = previous().line; consume(TokenType::LEFT_PAREN, "Expected '(' after 'ok'.");
        okExpr->value = expression(); consume(TokenType::RIGHT_PAREN, "Expected ')' after ok value."); return okExpr;
    }
    if (check(TokenType::FN)) return lambdaExpression();
    if (match({TokenType::LEFT_PAREN})) {
        auto leftParen = previous();
        if (check(TokenType::RIGHT_PAREN)) {
            auto rightParen = consume(TokenType::RIGHT_PAREN, "Expected ')' after empty tuple.");
            auto tupleExpr = std::make_shared<LM::Frontend::AST::TupleExpr>();
            tupleExpr->line = rightParen.line; return tupleExpr;
        }
        auto firstExpr = expression();
        if (match({TokenType::COMMA})) {
            std::vector<std::shared_ptr<LM::Frontend::AST::Expression>> elements; elements.push_back(firstExpr);
            do { if (check(TokenType::RIGHT_PAREN)) break; elements.push_back(expression()); } while (match({TokenType::COMMA}));
            auto rightParen = consume(TokenType::RIGHT_PAREN, "Expected ')' after tuple elements.");
            auto tupleExpr = std::make_shared<LM::Frontend::AST::TupleExpr>();
            tupleExpr->line = rightParen.line; tupleExpr->elements = elements; return tupleExpr;
        } else {
            auto rightParen = consume(TokenType::RIGHT_PAREN, "Expected ')' after expression.");
            auto groupingExpr = std::make_shared<LM::Frontend::AST::GroupingExpr>();
            groupingExpr->line = rightParen.line; groupingExpr->expression = firstExpr;
            if (cstMode && config.detailedExpressionNodes) {
                auto groupingCSTNode = std::make_unique<CST::Node>(CST::NodeKind::GROUPING_EXPR);
                groupingCSTNode->setDescription("grouping expression");
                auto cstGuard = CSTContextGuard(this, groupingCSTNode.get());
                groupingCSTNode->addToken(leftParen); groupingCSTNode->addToken(rightParen);
                attachTriviaFromToken(leftParen); attachTriviaFromToken(rightParen);
                groupingCSTNode->setSourceSpan(leftParen.start, rightParen.end);
                addChildToCurrentContext(std::move(groupingCSTNode));
            }
            return groupingExpr;
        }
    }
    if (match({TokenType::LEFT_BRACKET})) {
        auto leftBracket = previous();
        std::vector<std::shared_ptr<LM::Frontend::AST::Expression>> elements;
        if (!check(TokenType::RIGHT_BRACKET)) { 
            do { 
                elements.push_back(expression()); 
                // If we hit an error, skip to next comma or closing bracket
                if (hadError() && !check(TokenType::COMMA) && !check(TokenType::RIGHT_BRACKET)) {
                    while (!isAtEnd() && peek().type != TokenType::COMMA && peek().type != TokenType::RIGHT_BRACKET && peek().type != TokenType::SEMICOLON) {
                        advance();
                    }
                }
            } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_BRACKET)); 
        }
        auto rightBracket = consume(TokenType::RIGHT_BRACKET, "Expected ']' after list elements.");
        auto listExpr = std::make_shared<LM::Frontend::AST::ListExpr>();
        listExpr->line = rightBracket.line; listExpr->elements = elements;
        if (cstMode && config.detailedExpressionNodes) {
            auto listCSTNode = std::make_unique<CST::Node>(CST::NodeKind::LITERAL_EXPR);
            listCSTNode->setDescription("list literal expression");
            listCSTNode->addToken(leftBracket); listCSTNode->addToken(rightBracket);
            attachTriviaFromToken(leftBracket); attachTriviaFromToken(rightBracket);
            addChildToCurrentContext(std::move(listCSTNode));
        }
        return listExpr;
    }
    if (match({TokenType::LEFT_BRACE})) {
        auto leftBrace = previous();
        std::vector<std::pair<std::shared_ptr<LM::Frontend::AST::Expression>, std::shared_ptr<LM::Frontend::AST::Expression>>> entries;
        if (!check(TokenType::RIGHT_BRACE)) {
            do {
                std::shared_ptr<LM::Frontend::AST::Expression> key;
                if (check(TokenType::IDENTIFIER)) {
                    // Peek ahead to see if it's followed by a colon
                    // This allows bare identifiers as string keys in dictionaries: {name: "John"}
                    const auto& tokens = scanner.getTokens();
                    if (current + 1 < tokens.size() && tokens[current+1].type == TokenType::COLON) {
                        auto token = advance();
                        auto literal = std::make_shared<LM::Frontend::AST::LiteralExpr>();
                        literal->line = token.line;
                        literal->value = token.lexeme;
                        literal->literalType = TokenType::STRING;
                        key = literal;
                    } else {
                        key = expression();
                    }
                } else {
                    key = expression();
                }

                consume(TokenType::COLON, "Expected ':' after dictionary key.");
                auto value = expression(); entries.push_back({key, value});
            } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_BRACE));
        }
        auto rightBrace = consume(TokenType::RIGHT_BRACE, "Expected '}' after dictionary entries.");
        auto dictExpr = std::make_shared<LM::Frontend::AST::DictExpr>();
        dictExpr->line = rightBrace.line; dictExpr->entries = entries;
        if (cstMode && config.detailedExpressionNodes) {
            auto dictCSTNode = std::make_unique<CST::Node>(CST::NodeKind::LITERAL_EXPR);
            dictCSTNode->setDescription("dictionary literal expression");
            dictCSTNode->addToken(leftBrace); dictCSTNode->addToken(rightBrace);
            attachTriviaFromToken(leftBrace); attachTriviaFromToken(rightBrace);
            addChildToCurrentContext(std::move(dictCSTNode));
        }
        return dictExpr;
    }
    if (current > 0 && current < scanner.getTokens().size() && scanner.getTokens()[current-1].type == TokenType::LEFT_BRACE && scanner.getTokens()[current].type == TokenType::RIGHT_BRACE) {
        return makeErrorExpr("Empty dictionary not allowed here");
    } else if (match({TokenType::SELF})) {
        auto thisExpr = createNodeWithContext<LM::Frontend::AST::ThisExpr>();
        thisExpr->line = previous().line; attachTriviaFromToken(previous()); return thisExpr;
    } else if (match({TokenType::SUPER})) {
        auto superExpr = createNodeWithContext<LM::Frontend::AST::SuperExpr>();
        superExpr->line = previous().line; attachTriviaFromToken(previous()); return superExpr;
    } else {
        if (!isAtEnd() && !check(TokenType::SEMICOLON) && !check(TokenType::RIGHT_BRACE) && !check(TokenType::RIGHT_PAREN) && !check(TokenType::RIGHT_BRACKET)) {
            error("Expected expression.", false); advance();
        }
        return makeErrorExpr();
    }
}

std::shared_ptr<LM::Frontend::AST::LambdaExpr> Parser::lambdaExpression() {
    auto lambda = std::make_shared<LM::Frontend::AST::LambdaExpr>();
    lambda->line = peek().line;
    consume(TokenType::FN, "Expected 'fn' at start of lambda expression.");
    consume(TokenType::LEFT_PAREN, "Expected '(' after 'fn'.");
    if (!check(TokenType::RIGHT_PAREN)) {
        do {
            std::string paramName = consume(TokenType::IDENTIFIER, "Expected parameter name.").lexeme;
            std::shared_ptr<LM::Frontend::AST::TypeAnnotation> paramType = nullptr;
            if (match({TokenType::COLON})) paramType = parseTypeAnnotation();
            lambda->params.push_back({paramName, paramType});
        } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN));
    }
    consume(TokenType::RIGHT_PAREN, "Expected ')' after lambda parameters.");
    if (match({TokenType::COLON})) lambda->returnType = parseTypeAnnotation();
    consume(TokenType::LEFT_BRACE, "Expected '{' before lambda body.");
    auto lambdaBody = std::make_shared<LM::Frontend::AST::BlockStatement>();
    lambdaBody->line = previous().line;
    while (!check(TokenType::RIGHT_BRACE) && !isAtEnd()) lambdaBody->statements.push_back(declaration());
    consume(TokenType::RIGHT_BRACE, "Expected '}' after lambda body.");
    lambda->body = lambdaBody;
    return lambda;
}
