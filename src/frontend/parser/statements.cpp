#include "../parser.hh"
#include "../../error/debugger.hh"
#include <stdexcept>
#include <cstdio>
#include <limits>
#include <set>
#include <cmath>

using namespace LM::Frontend;
using namespace LM::Error;

std::shared_ptr<LM::Frontend::AST::Statement> Parser::declaration() {
    try {
        // Collect leading annotations (no-op now that @-annotations are removed).
        std::vector<Token> annotations = collectAnnotations();

        // Parse modifiers for module-level declarations.
        // Visibility: pub / prot only. Vars/fns are private by default when
        // neither is specified (no explicit 'private' keyword).
        // Method/frame modifiers (parallel to visibility, not interchangeable):
        //   static.
        LM::Frontend::AST::VisibilityLevel visibility = LM::Frontend::AST::VisibilityLevel::Private;
        bool hasExplicitVisibility = false;
        bool isStatic = false;

        while (check(TokenType::PUB) || check(TokenType::PROT) ||
               check(TokenType::STATIC)) {
            if (match({TokenType::PUB})) {
                visibility = LM::Frontend::AST::VisibilityLevel::Public;
                hasExplicitVisibility = true;
            } else if (match({TokenType::PROT})) {
                visibility = LM::Frontend::AST::VisibilityLevel::Protected;
                hasExplicitVisibility = true;
            } else if (match({TokenType::STATIC})) {
                isStatic = true;
            }
        }

        if (match({TokenType::FRAME})) {
            auto decl = frameDeclaration();
            if (decl) {
                decl->annotations = annotations;
                decl->visibility = visibility;
                decl->hasExplicitVisibility = hasExplicitVisibility;
            }
            return decl;
        }
        if (match({TokenType::MIXIN})) {
            auto decl = mixinDeclaration();
            if (decl) {
                decl->annotations = annotations;
                decl->visibility = visibility;
                decl->hasExplicitVisibility = hasExplicitVisibility;
            }
            return decl;
        }
        if (match({TokenType::STAGED})) {
            if (match({TokenType::FRAME})) {
                // Staged frame template (roadmaps.md item 1b): `staged frame Name(T: type) { ... }`.
                auto decl = frameDeclaration(true);
                if (decl) {
                    decl->annotations = annotations;
                    decl->isStaged = true;
                    decl->visibility = visibility;
                    decl->hasExplicitVisibility = hasExplicitVisibility;
                }
                return decl;
            }
            if (match({TokenType::TRAIT})) {
                auto decl = traitDeclaration(true);
                if (decl) {
                    decl->annotations = annotations;
                    decl->visibility = visibility;
                    decl->hasExplicitVisibility = hasExplicitVisibility;
                }
                return decl;
            }
            if (match({TokenType::FN})) {
                auto decl = function("function");
                if (decl) {
                    decl->annotations = annotations;
                    decl->visibility = visibility;
                    decl->isStatic = isStatic;
                    decl->isStaged = true;
                }
                return decl;
            }
            if (match({TokenType::VAR}) || match({TokenType::CONST}) || match({TokenType::VAL})) {
                bool isConst = (previous().type == TokenType::CONST || previous().type == TokenType::VAL);
                auto decl = varDeclaration();
                if (decl) {
                    decl->annotations = annotations;
                    if (auto varDecl = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(decl)) {
                        varDecl->visibility = visibility;
                        varDecl->isStatic = isStatic;
                        varDecl->isConst = isConst;
                    }
                    auto stagedStmt = std::make_shared<LM::Frontend::AST::StagedStatement>();
                    stagedStmt->line = decl->line;
                    stagedStmt->declaration = decl;
                    return stagedStmt;
                }
                return decl;
            }
            if (check(TokenType::LEFT_BRACE)) {
                consume(TokenType::LEFT_BRACE, "Expected '{' after 'staged'.");
                auto blk = block();
                auto stagedBlock = std::make_shared<LM::Frontend::AST::StagedBlockStatement>();
                stagedBlock->line = previous().line;
                stagedBlock->body = blk;
                return stagedBlock;
            }
            return stagedStatement();
        }
        if (match({TokenType::FN})) {
            auto decl = function("function");
            if (decl) {
                decl->annotations = annotations;
                decl->visibility = visibility;
                decl->isStatic = isStatic;
            }
            return decl;
        }
        // `gpu task|vertex|pixel|mesh` declarations and `gpu.shared` workgroup-local bindings.
        // `gpu` is contextual: it stays a plain identifier so `import std.gpu as gpu` keeps working.
        if (check(TokenType::IDENTIFIER) && peek().lexeme == "gpu") {
            const auto& toks = scanner.getTokens();
            auto tokAt = [&](size_t off) -> Token {
                size_t idx = current + off;
                if (idx < toks.size()) return toks[idx];
                return Token{TokenType::EOF_TOKEN, "", 0, 0, 0, {}, {}};
            };
            Token t1 = tokAt(1);
            if (t1.type == TokenType::DOT && tokAt(2).type == TokenType::IDENTIFIER &&
                tokAt(2).lexeme == "shared" &&
                (tokAt(3).type == TokenType::VAR || tokAt(3).type == TokenType::CONST || tokAt(3).type == TokenType::VAL)) {
                advance(); advance(); advance(); // consume `gpu`, `.`, `shared`
                bool isConst = false;
                if (match({TokenType::CONST}) || match({TokenType::VAL})) {
                    isConst = true;
                } else {
                    match({TokenType::VAR});
                }
                auto decl = varDeclaration();
                if (decl) {
                    decl->annotations = annotations;
                    if (auto varDecl = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(decl)) {
                        varDecl->visibility = visibility;
                        varDecl->isStatic = isStatic;
                        varDecl->isConst = isConst;
                        varDecl->gpuShared = true;
                        if (isConst && !varDecl->initializer) error("const/val declaration requires an initializer");
                    }
                }
                return decl;
            }
            LM::Frontend::AST::GpuStage stage = LM::Frontend::AST::GpuStage::None;
            std::string stageName;
            if (t1.type == TokenType::TASK) { stage = LM::Frontend::AST::GpuStage::Task; stageName = "task"; }
            else if (t1.type == TokenType::IDENTIFIER) {
                if (t1.lexeme == "vertex") { stage = LM::Frontend::AST::GpuStage::Vertex; stageName = "vertex"; }
                else if (t1.lexeme == "pixel") { stage = LM::Frontend::AST::GpuStage::Pixel; stageName = "pixel"; }
                else if (t1.lexeme == "mesh") { stage = LM::Frontend::AST::GpuStage::Mesh; stageName = "mesh"; }
            }
            if (stage != LM::Frontend::AST::GpuStage::None) {
                advance(); // consume `gpu`
                advance(); // consume stage token
                auto decl = function("gpu " + stageName, stage);
                if (decl) {
                    decl->annotations = annotations;
                    decl->visibility = visibility;
                    decl->isStatic = isStatic;
                }
                return decl;
            }
        }
        // const, val, and var all produce a VarDeclaration; const/val set isConst=true.
        if (match({TokenType::VAR}) || match({TokenType::CONST}) || match({TokenType::VAL})) {
            bool isConst = (previous().type == TokenType::CONST || previous().type == TokenType::VAL);
            auto decl = varDeclaration();
            if (decl) {
                decl->annotations = annotations;
                if (auto varDecl = std::dynamic_pointer_cast<LM::Frontend::AST::VarDeclaration>(decl)) {
                    varDecl->visibility = visibility;
                    varDecl->isStatic = isStatic;
                    varDecl->isConst = isConst;
                    if (isConst && !varDecl->initializer) {
                        error("const/val declaration requires an initializer");
                    }
                }
            }
            return decl;
        }
        if (match({TokenType::ENUM})) {
            auto decl = enumDeclaration();
            if (decl) {
                decl->annotations = annotations;
                decl->visibility = visibility;
                decl->hasExplicitVisibility = hasExplicitVisibility;
            }
            return decl;
        }
        if (match({TokenType::IMPORT})) {
            auto decl = importStatement();
            if (decl) {
                decl->annotations = annotations;
                decl->visibility = visibility;
                decl->hasExplicitVisibility = hasExplicitVisibility;
            }
            return decl;
        }
        if (match({TokenType::TYPE})) {
            auto decl = typeDeclaration();
            if (decl) decl->annotations = annotations;
            return decl;
        }
        if (match({TokenType::TRAIT})) {
            auto decl = traitDeclaration();
            if (decl) {
                decl->annotations = annotations;
                decl->visibility = visibility;
                decl->hasExplicitVisibility = hasExplicitVisibility;
            }
            return decl;
        }
        if (match({TokenType::MODULE})) {
            auto decl = moduleDeclaration();
            if (decl) decl->annotations = annotations;
            return decl;
        }

        auto stmt = statement();
        if (stmt) stmt->annotations = annotations;
        return stmt;
    } catch (const std::runtime_error &e) {
        if (std::string(e.what()).find("Too many syntax errors") != std::string::npos) {
            throw;
        }
        synchronize();
        return nullptr;
    } catch (const std::exception &e) {
        synchronize();
        return nullptr;
    }
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::varDeclaration() {
    int line = previous().line;

    if (check(TokenType::LEFT_PAREN)) {
        auto destructuring = std::make_shared<LM::Frontend::AST::DestructuringDeclaration>();
        destructuring->line = line;
        destructuring->isTuple = true;
        
        advance(); // consume '('
        
        Token firstName = consume(TokenType::IDENTIFIER, "Expected variable name in tuple destructuring.");
        destructuring->names.push_back(firstName.lexeme);
        
        while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN)) {
            Token varName = consume(TokenType::IDENTIFIER, "Expected variable name in tuple destructuring.");
            destructuring->names.push_back(varName.lexeme);
        }
        
        consume(TokenType::RIGHT_PAREN, "Expected ')' after tuple destructuring variables.");
        
        consume(TokenType::EQUAL, "Expected '=' in tuple destructuring assignment.");
        destructuring->initializer = expression();
        
        consume(TokenType::SEMICOLON, "Expected ';' after variable declaration.");
        
        return destructuring;
    }

    auto var = createNodeWithContext<LM::Frontend::AST::VarDeclaration>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    var->line = line;

    Token name = consume(TokenType::IDENTIFIER, "Expected variable name.");
    var->name = name.lexeme;

    if (match({TokenType::COLON})) {
        var->type = parseTypeAnnotation();
    }

    if (match({TokenType::EQUAL})) {
        var->initializer = expression();
    }

    consume(TokenType::SEMICOLON, "Expected ';' after variable declaration.");
    
    return var;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::statement() {
    if (check(TokenType::SEMICOLON)) {
        advance();
        auto emptyStmt = std::make_shared<LM::Frontend::AST::ExprStatement>();
        emptyStmt->line = previous().line;
        emptyStmt->expression = nullptr;
        return emptyStmt;
    }
    
    if (isAtEnd() || check(TokenType::EOF_TOKEN)) {
        auto emptyStmt = std::make_shared<LM::Frontend::AST::ExprStatement>();
        emptyStmt->line = previous().line;
        emptyStmt->expression = nullptr;
        return emptyStmt;
    }

    if (check(TokenType::RIGHT_BRACE)) {
        if (blockStack.empty()) {
            error("Unexpected '}' outside of block.");
            advance();
            return nullptr;
        }
        auto emptyStmt = std::make_shared<LM::Frontend::AST::ExprStatement>();
        emptyStmt->line = previous().line;
        emptyStmt->expression = nullptr;
        return emptyStmt;
    }
    
    if (match({TokenType::IF})) return ifStatement();
    if (match({TokenType::WHILE})) return whileStatement();
    if (match({TokenType::FOR})) return forStatement();
    if (match({TokenType::BREAK})) return breakStatement();
    if (match({TokenType::CONTINUE})) return continueStatement();
    if (match({TokenType::ITER})) return iterStatement();
    if (match({TokenType::LEFT_BRACE})) return block();
    if (match({TokenType::RETURN})) return returnStatement();
    if (match({TokenType::PARALLEL})) return parallelStatement();
    if (match({TokenType::CONCURRENT})) return concurrentStatement();
    if (match({TokenType::TASK})) return taskStatement();
    if (match({TokenType::WORKER})) return workerStatement();
    if (match({TokenType::MATCH})) return matchStatement();
    if (match({TokenType::UNSAFE})) return unsafeBlock();
    if (match({TokenType::CONTRACT})) return contractStatement();
    if (match({TokenType::STAGED})) return stagedStatement();

    return expressionStatement();
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::expressionStatement() {
    try {
        auto stmt = createNodeWithContext<LM::Frontend::AST::ExprStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
        stmt->line = peek().line;
        auto expr = expression();
        stmt->expression = expr;
        match({TokenType::SEMICOLON});
        return stmt;
    } catch (const std::runtime_error &e) {
        if (std::string(e.what()).find("Too many syntax errors") != std::string::npos) {
            throw;
        }
        auto stmt = createNodeWithContext<LM::Frontend::AST::ExprStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
        stmt->line = peek().line;
        stmt->expression = nullptr;
        return stmt;
    } catch (const std::exception &e) {
        auto stmt = createNodeWithContext<LM::Frontend::AST::ExprStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
        stmt->line = peek().line;
        stmt->expression = nullptr;
        return stmt;
    }
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::ifStatement() {
    auto stmt = createNodeWithContext<LM::Frontend::AST::IfStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    Token ifToken = previous();
    stmt->line = ifToken.line;

    CST::Node* ifCSTNode = nullptr;
    if (cstMode && !cstContextStack.empty()) {
        ifCSTNode = cstContextStack.top();
        if (ifCSTNode && ifCSTNode->kind == CST::NodeKind::IF_STATEMENT) {
            ifCSTNode->setDescription("if statement");
            ifCSTNode->addToken(ifToken);
        }
    }

    Token leftParen = consumeWithTrivia(TokenType::LEFT_PAREN, "Expected '(' after 'if'.");
    if (cstMode && ifCSTNode) ifCSTNode->addToken(leftParen);
    
    size_t conditionStart = current;
    stmt->condition = expression();
    size_t conditionEnd = current;
    
    if (cstMode && ifCSTNode) {
        const auto& tokens = scanner.getTokens();
        for (size_t i = conditionStart; i < conditionEnd; ++i) {
            if (i < tokens.size()) ifCSTNode->addToken(tokens[i]);
        }
    }
    
    Token rightParen = consumeWithTrivia(TokenType::RIGHT_PAREN, "Expected ')' after if condition.");
    if (cstMode && ifCSTNode) ifCSTNode->addToken(rightParen);

    stmt->thenBranch = parseStatementWithContext("if", ifToken);

    while (match({TokenType::ELIF})) {
        Token elifToken = previous();
        auto elifStmt = createNodeWithContext<LM::Frontend::AST::IfStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
        elifStmt->line = elifToken.line;
        
        CST::Node* elifCSTNode = nullptr;
        if (cstMode && !cstContextStack.empty()) {
            elifCSTNode = cstContextStack.top();
            if (elifCSTNode && elifCSTNode->kind == CST::NodeKind::IF_STATEMENT) {
                elifCSTNode->setDescription("elif statement");
                elifCSTNode->addToken(elifToken);
            }
        }
        
        Token elifLeftParen = consumeWithTrivia(TokenType::LEFT_PAREN, "Expected '(' after 'elif'.");
        if (cstMode && elifCSTNode) elifCSTNode->addToken(elifLeftParen);
        
        size_t elifConditionStart = current;
        elifStmt->condition = expression();
        size_t elifConditionEnd = current;
        
        if (cstMode && elifCSTNode) {
            const auto& tokens = scanner.getTokens();
            for (size_t i = elifConditionStart; i < elifConditionEnd; ++i) {
                if (i < tokens.size()) elifCSTNode->addToken(tokens[i]);
            }
        }
        
        Token elifRightParen = consumeWithTrivia(TokenType::RIGHT_PAREN, "Expected ')' after elif condition.");
        if (cstMode && elifCSTNode) elifCSTNode->addToken(elifRightParen);
        
        elifStmt->thenBranch = parseStatementWithContext("elif", elifToken);
        
        
        if (!stmt->elseBranch) {
            stmt->elseBranch = elifStmt;
        } else {
            auto current = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(stmt->elseBranch);
            while (current && current->elseBranch && std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(current->elseBranch)) {
                current = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(current->elseBranch);
            }
            if (current) current->elseBranch = elifStmt;
        }
    }

    if (match({TokenType::ELSE})) {
        Token elseToken = previous();
        if (cstMode && ifCSTNode) ifCSTNode->addToken(elseToken);
        auto elseStmt = parseStatementWithContext("else", elseToken);
        if (!stmt->elseBranch) {
            stmt->elseBranch = elseStmt;
        } else {
            auto current = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(stmt->elseBranch);
            while (current && current->elseBranch && std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(current->elseBranch)) {
                current = std::dynamic_pointer_cast<LM::Frontend::AST::IfStatement>(current->elseBranch);
            }
            if (current) current->elseBranch = elseStmt;
        }
    }

    return stmt;
}

std::shared_ptr<LM::Frontend::AST::BlockStatement> Parser::block() {
    auto block = createNodeWithContext<LM::Frontend::AST::BlockStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    Token leftBrace = previous();
    block->line = leftBrace.line;
    
    CST::Node* blockCSTNode = nullptr;
    if (cstMode) {
        auto cstNode = std::make_unique<CST::Node>(CST::NodeKind::BLOCK_STATEMENT, leftBrace.start, 0);
        cstNode->setDescription("block statement");
        cstNode->addToken(leftBrace);
        blockCSTNode = cstNode.get();
        addChildToCurrentContext(std::move(cstNode));
        pushCSTContext(blockCSTNode);
    }

    if (check(TokenType::RIGHT_BRACE)) {
        Token rightBrace = consume(TokenType::RIGHT_BRACE, "Expected '}' after block.");
        if (cstMode && blockCSTNode) {
            blockCSTNode->addToken(rightBrace);
            blockCSTNode->endPos = rightBrace.end;
            popCSTContext();
        }
        return block;
    }

    while (!check(TokenType::RIGHT_BRACE) && !isAtEnd()) {
        size_t startTokenIdx = current;
        try {
            if (in_concurrent_block) {
                // task/worker are now keywords (TASK/WORKER tokens), not identifiers.
                if (peek().type == TokenType::TASK) {
                    advance();
                    auto stmt = taskStatement();
                    block->statements.push_back(stmt);
                    continue;
                }
                if (peek().type == TokenType::WORKER) {
                    advance();
                    auto stmt = workerStatement();
                    block->statements.push_back(stmt);
                    continue;
                }
            }
            auto declaration = this->declaration();
            if (declaration) block->statements.push_back(declaration);
        } catch (const std::runtime_error &e) {
            if (std::string(e.what()).find("Too many syntax errors") != std::string::npos) throw;
            synchronize();
        } catch (const std::exception &e) {
            synchronize();
        }
        if (current == startTokenIdx) {
            synchronize();
        }
    }

    Token rightBrace = consume(TokenType::RIGHT_BRACE, "Expected '}' after block.");
    if (cstMode && blockCSTNode) {
        blockCSTNode->addToken(rightBrace);
        blockCSTNode->endPos = rightBrace.end;
        popCSTContext();
    }
    return block;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::forStatement() {
    auto stmt = createNodeWithContext<LM::Frontend::AST::ForStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    Token forToken = previous();
    stmt->line = forToken.line;

    CST::Node* forCSTNode = nullptr;
    if (cstMode && !cstContextStack.empty()) {
        forCSTNode = cstContextStack.top();
        if (forCSTNode && forCSTNode->kind == CST::NodeKind::FOR_STATEMENT) {
            forCSTNode->setDescription("for statement");
            forCSTNode->addToken(forToken);
        }
    }

    Token leftParen = consumeWithTrivia(TokenType::LEFT_PAREN, "Expected '(' after 'for'.");
    if (cstMode && forCSTNode) forCSTNode->addToken(leftParen);

    if (match({TokenType::SEMICOLON})) {
        if (cstMode && forCSTNode) forCSTNode->addToken(previous());
        stmt->initializer = nullptr;
    } else if (match({TokenType::VAR})) {
        Token varToken = previous();
        if (cstMode && forCSTNode) forCSTNode->addToken(varToken);
        Token name = consumeWithTrivia(TokenType::IDENTIFIER, "Expected variable name.");
        if (cstMode && forCSTNode) forCSTNode->addToken(name);
        auto varDecl = std::make_shared<LM::Frontend::AST::VarDeclaration>();
        varDecl->line = name.line;
        varDecl->name = name.lexeme;
        if (match({TokenType::COLON})) {
            if (cstMode && forCSTNode) forCSTNode->addToken(previous());
            varDecl->type = parseTypeAnnotation();
        }
        if (match({TokenType::EQUAL})) {
            if (cstMode && forCSTNode) forCSTNode->addToken(previous());
            size_t start = current;
            varDecl->initializer = expression();
            if (cstMode && forCSTNode) {
                for (size_t i = start; i < current && i < scanner.getTokens().size(); i++) forCSTNode->addToken(scanner.getTokens()[i]);
            }
        }
        stmt->initializer = varDecl;
        Token semi1 = consumeWithTrivia(TokenType::SEMICOLON, "Expected ';' after var declaration.");
        if (cstMode && forCSTNode) forCSTNode->addToken(semi1);
    } else {
        stmt->initializer = expressionStatement();
    }

    if (!check(TokenType::SEMICOLON)) {
        size_t start = current;
        stmt->condition = expression();
        if (cstMode && forCSTNode) {
            for (size_t i = start; i < current && i < scanner.getTokens().size(); i++) forCSTNode->addToken(scanner.getTokens()[i]);
        }
    }
    Token semi2 = consumeWithTrivia(TokenType::SEMICOLON, "Expected ';' after loop condition.");
    if (cstMode && forCSTNode) forCSTNode->addToken(semi2);

    if (!check(TokenType::RIGHT_PAREN)) {
        size_t start = current;
        stmt->increment = expression();
        if (cstMode && forCSTNode) {
            for (size_t i = start; i < current && i < scanner.getTokens().size(); i++) forCSTNode->addToken(scanner.getTokens()[i]);
        }
    }

    Token rightParen = consumeWithTrivia(TokenType::RIGHT_PAREN, "Expected ')' after for clauses.");
    if (cstMode && forCSTNode) forCSTNode->addToken(rightParen);

    stmt->body = parseStatementWithContext("for", forToken);
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::whileStatement() {
    auto stmt = createNodeWithContext<LM::Frontend::AST::WhileStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    Token whileToken = previous();
    stmt->line = whileToken.line;

    CST::Node* whileCSTNode = nullptr;
    if (cstMode && !cstContextStack.empty()) {
        whileCSTNode = cstContextStack.top();
        if (whileCSTNode && whileCSTNode->kind == CST::NodeKind::WHILE_STATEMENT) {
            whileCSTNode->setDescription("while statement");
            whileCSTNode->addToken(whileToken);
        }
    }

    Token leftParen = consumeWithTrivia(TokenType::LEFT_PAREN, "Expected '(' after 'while'.");
    if (cstMode && whileCSTNode) whileCSTNode->addToken(leftParen);
    
    size_t conditionStart = current;
    stmt->condition = expression();
    size_t conditionEnd = current;
    
    if (cstMode && whileCSTNode) {
        for (size_t i = conditionStart; i < conditionEnd && i < scanner.getTokens().size(); i++) whileCSTNode->addToken(scanner.getTokens()[i]);
    }
    
    Token rightParen = consumeWithTrivia(TokenType::RIGHT_PAREN, "Expected ')' after while condition.");
    if (cstMode && whileCSTNode) whileCSTNode->addToken(rightParen);

    stmt->body = parseStatementWithContext("while", whileToken);
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::FunctionDeclaration> Parser::function(const std::string& kind, LM::Frontend::AST::GpuStage gpuStage) {
    auto func = createNodeWithContext<LM::Frontend::AST::FunctionDeclaration>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    func->line = previous().line;
    attachTriviaFromToken(previous());
    func->gpuStage = gpuStage;
    const bool isGpu = (gpuStage != LM::Frontend::AST::GpuStage::None);

    Token name = consume(TokenType::IDENTIFIER, "Expected " + kind + " name.");
    func->name = name.lexeme;

    if (match({TokenType::LEFT_BRACKET})) {
        do {
            func->genericParams.push_back(consume(TokenType::IDENTIFIER, "Expected generic parameter name.").lexeme);
        } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_BRACKET));
        consume(TokenType::RIGHT_BRACKET, "Expected ']' after generic parameters.");
    }

    size_t sig_begin = current;
    consume(TokenType::LEFT_PAREN, "Expected '(' after " + kind + " name.");

    if (!check(TokenType::RIGHT_PAREN)) {
        do {
            bool isStagedParam = match({TokenType::STAGED});
            // Shader inputs may be prefixed with `in` (e.g. `gpu pixel name(in pos: Vec3)`).
            if (isGpu) match({TokenType::IN});
            auto paramName = consume(TokenType::IDENTIFIER, "Expected parameter name.").lexeme;
            std::shared_ptr<LM::Frontend::AST::TypeAnnotation> paramType = nullptr;
            if (match({TokenType::COLON})) paramType = parseTypeAnnotation();

            if (match({TokenType::EQUAL})) {
                std::shared_ptr<LM::Frontend::AST::Expression> defaultValue = expression();
                func->optionalParams.push_back({paramName, {paramType, defaultValue}});
            } else if (paramType && paramType->isOptional) {
                func->optionalParams.push_back({paramName, {paramType, nullptr}});
            } else {
                func->params.push_back({paramName, paramType});
                func->stagedParams.push_back(isStagedParam);
            }
        } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN));
    }

    consume(TokenType::RIGHT_PAREN, "Expected ')' after parameters.");

    if (match({TokenType::COLON})) {
        func->returnType = parseTypeAnnotation();
        if (func->returnType && (*func->returnType)->isFallible) {
            func->canFail = true;
            func->declaredErrorTypes = (*func->returnType)->errorTypes;
        }
    }

    // GPU launch geometry: `threads(x, y, z)` for task/mesh stages and
    // `limits(vertices = n, primitives = m)` for the mesh stage.
    if (isGpu && (gpuStage == LM::Frontend::AST::GpuStage::Task || gpuStage == LM::Frontend::AST::GpuStage::Mesh)) {
        if (check(TokenType::IDENTIFIER) && peek().lexeme == "threads") {
            advance();
            consume(TokenType::LEFT_PAREN, "Expected '(' after 'threads'.");
            for (int i = 0; i < 3; i++) {
                func->gpuThreads.push_back(expression());
                if (i < 2) consume(TokenType::COMMA, "Expected ',' between thread dimensions.");
            }
            consume(TokenType::RIGHT_PAREN, "Expected ')' after thread dimensions.");
        } else {
            error("gpu " + kind + " requires a threads(x, y, z) clause.");
        }
    }
    if (isGpu && gpuStage == LM::Frontend::AST::GpuStage::Mesh) {
        if (check(TokenType::IDENTIFIER) && peek().lexeme == "limits") {
            advance();
            consume(TokenType::LEFT_PAREN, "Expected '(' after 'limits'.");
            while (!check(TokenType::RIGHT_PAREN) && !isAtEnd()) {
                std::string key = consume(TokenType::IDENTIFIER, "Expected limit name.").lexeme;
                consume(TokenType::EQUAL, "Expected '=' after limit name.");
                auto val = expression();
                if (key == "vertices") func->gpuMaxVertices = val;
                else if (key == "primitives") func->gpuMaxPrimitives = val;
                else error("Unknown mesh limit: " + key);
                if (!match({TokenType::COMMA})) break;
            }
            consume(TokenType::RIGHT_PAREN, "Expected ')' after limits.");
        } else {
            error("gpu mesh requires a limits(vertices = n, primitives = m) clause.");
        }
    }

    if (check(TokenType::SEMICOLON)) {
        advance();
        func->body = nullptr;
    } else {
        try {
            Token leftBrace = consume(TokenType::LEFT_BRACE, "Expected '{' before " + kind + " body.");
            pushBlockContext("function", leftBrace);
            func->body = block();
            popBlockContext();
        } catch (const std::exception& e) {
            popBlockContext();
            if (std::string(e.what()).find("Too many syntax errors") != std::string::npos) throw;
            synchronize();
        }
    }

    if (!func->isStaged && !hadError() && func->body) {
        auto is_meta = [](const std::shared_ptr<LM::Frontend::AST::TypeAnnotation>& ann) {
            return ann && !ann->isStagedCall &&
                   (ann->typeName == "type" || ann->typeName == "enum" || ann->typeName == "frame" ||
                    ann->typeName == "Comparable" || ann->typeName == "Equatable");
        };
        std::function<bool(const std::shared_ptr<LM::Frontend::AST::TypeAnnotation>&, const std::string&)> ann_uses =
            [&](const std::shared_ptr<LM::Frontend::AST::TypeAnnotation>& a, const std::string& tname) -> bool {
            if (!a) return false;
            if (!a->isStagedCall && a->typeName == tname) return true;
            if (ann_uses(a->elementType, tname) || ann_uses(a->keyType, tname) ||
                ann_uses(a->valueType, tname) || ann_uses(a->returnType, tname)) return true;
            for (const auto& t : a->tupleTypes) if (ann_uses(t, tname)) return true;
            for (const auto& fp : a->functionParameters) if (ann_uses(fp.type, tname)) return true;
            for (const auto& t : a->functionParams) if (ann_uses(t, tname)) return true;
            for (const auto& t : a->unionTypes) if (ann_uses(t, tname)) return true;
            for (const auto& t : a->stagedCallArgs) if (ann_uses(t, tname)) return true;
            return false;
        };
        bool has_type_param = false;
        for (size_t pi = 0; pi < func->params.size() && !has_type_param; ++pi) {
            const auto& p = func->params[pi];
            if (is_meta(p.second)) { has_type_param = true; break; }
            if (p.second && !p.second->isStagedCall) {
                if (func->returnType && ann_uses(*func->returnType, p.first)) { has_type_param = true; break; }
                for (size_t pj = 0; pj < func->params.size(); ++pj) {
                    if (pj != pi && ann_uses(func->params[pj].second, p.first)) { has_type_param = true; break; }
                }
                for (const auto& op : func->optionalParams) {
                    if (ann_uses(op.second.first, p.first)) { has_type_param = true; break; }
                }
            }
        }
        if (has_type_param) {
            func->isGenericTemplate = true;
            const auto& all = scanner.getTokens();
            for (size_t ti = sig_begin; ti < current && ti < all.size(); ++ti) {
                const Token& t = all[ti];
                if (t.type == TokenType::WHITESPACE || t.type == TokenType::NEWLINE ||
                    t.type == TokenType::COMMENT_LINE || t.type == TokenType::COMMENT_BLOCK)
                    continue;
                func->templateTokens.push_back(t);
            }
            // Definition-time syntax validation: re-parse the captured
            // signature+body as a plain function so errors surface even when
            // the template is never instantiated.
            validateTemplateSyntax(
                {Token(TokenType::FN, "fn", func->line),
                 Token(TokenType::IDENTIFIER, "__lymar_tpl_fn", func->line)},
                func->templateTokens, {});
        }
    }

    return func;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::returnStatement() {
    auto stmt = std::make_shared<LM::Frontend::AST::ReturnStatement>();
    stmt->line = previous().line;
    if (!check(TokenType::SEMICOLON) && !check(TokenType::RIGHT_BRACE)) stmt->value = expression();
    match({TokenType::SEMICOLON});
    return stmt;
}

void Parser::parseConcurrencyParams(std::string& channel, std::string& mode, std::string& cores, std::string& onError, std::string& timeout, std::string& grace, std::string& onTimeout, std::string& order) {
    bool has_parens = match({TokenType::LEFT_PAREN});
    if (!has_parens && check(TokenType::IDENTIFIER)) {
        std::string paramName = consume(TokenType::IDENTIFIER, "Expected parameter name").lexeme;
        if (match({TokenType::EQUAL})) {
            std::string paramValue;
            if (check(TokenType::IDENTIFIER)) {
                paramValue = consume(TokenType::IDENTIFIER, "Expected identifier").lexeme;
                if (paramName == "order" && match({TokenType::LEFT_PAREN})) {
                    if (!check(TokenType::INT_LITERAL)) error("Window order requires an integer window size");
                    else paramValue += "(" + advance().lexeme + ")";
                    consume(TokenType::RIGHT_PAREN, "Expected ')' after Window size");
                }
                if (paramName == "ch") channel = paramValue;
                else if (paramName == "mode") mode = paramValue;
                else if (paramName == "cores") cores = paramValue;
                else if (paramName == "on_error") onError = paramValue;
                else if (paramName == "timeout") timeout = paramValue;
                else if (paramName == "grace") grace = paramValue;
                else if (paramName == "on_timeout") onTimeout = paramValue;
                else if (paramName == "order") order = paramValue;
                else error("Unknown parameter: " + paramName);
                return;
            }
        }
    }
    if (has_parens) {
        while (!check(TokenType::RIGHT_PAREN) && !isAtEnd()) {
            std::string paramName = consume(TokenType::IDENTIFIER, "Expected parameter name").lexeme;
            if (match({TokenType::COLON})) {
                consume(TokenType::IDENTIFIER, "Expected type name after ':'");
                if (!match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN)) { error("Expected ',' or ')' after type annotation"); break; }
                continue;
            } else if (match({TokenType::EQUAL})) {}
            else { error("Expected '=' or ':' after parameter name"); break; }
            std::string paramValue;
            if (check(TokenType::STRING)) {
                paramValue = consume(TokenType::STRING, "Expected string value").lexeme;
                if (paramValue.size() >= 2) paramValue = paramValue.substr(1, paramValue.size() - 2);
            } else if (check(TokenType::INT_LITERAL) || check(TokenType::FLOAT_LITERAL) || check(TokenType::SCIENTIFIC_LITERAL)) {
                paramValue = advance().lexeme;
                if (check(TokenType::IDENTIFIER)) {
                    std::string unit = peek().lexeme;
                    if (unit == "s" || unit == "ms" || unit == "us" || unit == "ns") { advance(); paramValue += unit; }
                }
            } else if (check(TokenType::IDENTIFIER)) {
                paramValue = consume(TokenType::IDENTIFIER, "Expected identifier").lexeme;
                if (paramName == "order" && match({TokenType::LEFT_PAREN})) {
                    if (!check(TokenType::INT_LITERAL)) error("Window order requires an integer window size");
                    else paramValue += "(" + advance().lexeme + ")";
                    consume(TokenType::RIGHT_PAREN, "Expected ')' after Window size");
                }
            }
            else { error("Expected string, number, or identifier as parameter value"); break; }
            if (paramName == "ch") channel = paramValue;
            else if (paramName == "mode") mode = paramValue;
            else if (paramName == "cores") cores = paramValue;
            else if (paramName == "on_error") onError = paramValue;
            else if (paramName == "timeout") timeout = paramValue;
            else if (paramName == "grace") grace = paramValue;
            else if (paramName == "on_timeout") onTimeout = paramValue;
            else if (paramName == "order") order = paramValue;
            else error("Unknown parameter: " + paramName);
            if (!match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN)) { error("Expected ',' or ')' after parameter"); break; }
        }
        consume(TokenType::RIGHT_PAREN, "Expected ')' after parameters");
    }
}

std::shared_ptr<LM::Frontend::AST::FrameDeclaration> Parser::frameDeclaration(bool staged) {
    auto frameDecl = createNodeWithContext<LM::Frontend::AST::FrameDeclaration>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    frameDecl->line = previous().line;
    Token name = consume(TokenType::IDENTIFIER, "Expected frame name.");
    frameDecl->name = name.lexeme;
    if (staged) {
        // Meta-parameter list: `(T: type, E: frame, ...)`. Every parameter must carry a
        // stage-0 kind bound; value parameters are not supported for templates (an
        // instantiation is a pure substitution, it never runs stage-0 control flow).
        if (!check(TokenType::LEFT_PAREN)) {
            error("staged frame requires a template parameter list, e.g. `staged frame Option(T: type) { ... }`");
        } else {
            consume(TokenType::LEFT_PAREN, "Expected '(' after staged frame name.");
            if (!check(TokenType::RIGHT_PAREN)) {
                do {
                    Token pname = consume(TokenType::IDENTIFIER, "Expected template parameter name.");
                    consume(TokenType::COLON, "Expected ':' after template parameter name.");
                    auto pbound = parseTypeAnnotation();
                    if (!pbound) { error("Expected kind bound ('type', 'enum', or 'frame') for staged frame parameter."); break; }
                    frameDecl->templateParams.push_back({pname.lexeme, pbound});
                } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN));
            }
            consume(TokenType::RIGHT_PAREN, "Expected ')' after staged frame parameters.");
        }
    }
    if (match({TokenType::COLON})) {
        do {
            auto ann = parseTypeAnnotation();
            if (ann && ann->isStagedCall) {
                frameDecl->implementsAnnotations.push_back(ann);
            } else if (ann && !ann->typeName.empty()) {
                frameDecl->implements.push_back(ann->typeName);
            }
        } while (match({TokenType::COMMA}));
    }
    Token leftBrace = consume(TokenType::LEFT_BRACE, "Expected '{' before frame body.");
    pushBlockContext("frame", leftBrace);
    // Template capture window: every token between the braces is preserved verbatim so the
    // type checker can substitute type arguments for meta-parameters and re-parse.
        const size_t body_begin = current;
    while (!check(TokenType::RIGHT_BRACE) && !isAtEnd()) {
            LM::Frontend::AST::VisibilityLevel visibility = LM::Frontend::AST::VisibilityLevel::Private;
        bool memberStatic = false;
        while (check(TokenType::PUB) || check(TokenType::PROT) ||
               check(TokenType::STATIC)) {
            if (match({TokenType::PUB})) visibility = LM::Frontend::AST::VisibilityLevel::Public;
            else if (match({TokenType::PROT})) visibility = LM::Frontend::AST::VisibilityLevel::Protected;
            else if (match({TokenType::STATIC})) memberStatic = true;
        }
        if (check(TokenType::IDENTIFIER) && peek().lexeme == "init") {
            Token initTok = advance(); consume(TokenType::LEFT_PAREN, "Expected '(' after 'init'.");
            auto initMethod = std::make_shared<LM::Frontend::AST::FrameMethod>();
            initMethod->line = initTok.line;
            initMethod->name = "init"; initMethod->visibility = visibility; initMethod->isInit = true;
            initMethod->isStatic = memberStatic;
            if (!check(TokenType::RIGHT_PAREN)) {
                do {
                    auto paramName = consume(TokenType::IDENTIFIER, "Expected parameter name.").lexeme;
                    consume(TokenType::COLON, "Expected ':' after parameter name.");
                    auto paramType = parseTypeAnnotation();
                    if (match({TokenType::EQUAL})) {
                        std::shared_ptr<LM::Frontend::AST::Expression> defaultValue = expression();
                        initMethod->optionalParams.push_back({paramName, {paramType, defaultValue}});
                    } else if (paramType && paramType->isOptional) initMethod->optionalParams.push_back({paramName, {paramType, nullptr}});
                    else initMethod->parameters.push_back({paramName, paramType});
                } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN));
            }
            consume(TokenType::RIGHT_PAREN, "Expected ')' after parameters.");
            if (match({TokenType::COLON})) initMethod->returnType = parseTypeAnnotation();
            consume(TokenType::LEFT_BRACE, "Expected '{' before init body.");
            initMethod->body = block();
            frameDecl->init = initMethod;
        } else if (check(TokenType::IDENTIFIER) && peek().lexeme == "deinit") {
            Token deinitTok = advance(); consume(TokenType::LEFT_PAREN, "Expected '(' after 'deinit'.");
            auto deinitMethod = std::make_shared<LM::Frontend::AST::FrameMethod>();
            deinitMethod->line = deinitTok.line;
            deinitMethod->name = "deinit"; deinitMethod->visibility = visibility; deinitMethod->isDeinit = true;
            deinitMethod->isStatic = memberStatic;
            if (!check(TokenType::RIGHT_PAREN)) error("deinit() method cannot have parameters.");
            consume(TokenType::RIGHT_PAREN, "Expected ')' after deinit.");
            consume(TokenType::LEFT_BRACE, "Expected '{' before deinit body.");
            deinitMethod->body = block();
            frameDecl->deinit = deinitMethod;
        } else if (check(TokenType::IDENTIFIER)) {
            Token fieldName = advance();
            if (check(TokenType::COLON)) {
                advance();
                auto field = std::make_shared<LM::Frontend::AST::FrameField>();
                field->line = fieldName.line;
                field->name = fieldName.lexeme;
                field->type = parseTypeAnnotation();
                field->visibility = visibility;
                if (match({TokenType::EQUAL})) field->defaultValue = expression();
                consume(TokenType::SEMICOLON, "Expected ';' after field declaration.");
                frameDecl->fields.push_back(field);
            } else {
                error("Expected ':' after field name in frame member declaration.");
                while (!isAtEnd() && peek().type != TokenType::RIGHT_BRACE && peek().type != TokenType::SEMICOLON) advance();
                if (check(TokenType::SEMICOLON)) advance();
                break;
            }
        } else if (match({TokenType::FN})) {
            Token fnTok = previous();
            auto frameMethod = std::make_shared<LM::Frontend::AST::FrameMethod>();
            frameMethod->visibility = visibility;
            frameMethod->isStatic = memberStatic;
            Token methodName = consume(TokenType::IDENTIFIER, "Expected method name.");
            frameMethod->line = methodName.line > 0 ? methodName.line : fnTok.line;
            frameMethod->name = methodName.lexeme;
            size_t sig_begin = current;
            consume(TokenType::LEFT_PAREN, "Expected '(' after method name.");
            if (!check(TokenType::RIGHT_PAREN)) {
                do {
                    auto paramName = consume(TokenType::IDENTIFIER, "Expected parameter name.").lexeme;
                    consume(TokenType::COLON, "Expected ':' after parameter name.");
                    auto paramType = parseTypeAnnotation();
                    if (match({TokenType::EQUAL})) {
                        std::shared_ptr<LM::Frontend::AST::Expression> defaultValue = expression();
                        frameMethod->optionalParams.push_back({paramName, {paramType, defaultValue}});
                    } else if (paramType && paramType->isOptional) frameMethod->optionalParams.push_back({paramName, {paramType, nullptr}});
                    else frameMethod->parameters.push_back({paramName, paramType});
                } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN));
            }
            consume(TokenType::RIGHT_PAREN, "Expected ')' after parameters.");
            if (match({TokenType::COLON})) frameMethod->returnType = parseTypeAnnotation();
            if (match({TokenType::SEMICOLON})) {
                frameMethod->body = nullptr;
            } else {
                consume(TokenType::LEFT_BRACE, "Expected '{' or ';' after method declaration.");
                frameMethod->body = block();
            }
            if (!hadError() && frameMethod->body) {
                std::function<bool(const std::shared_ptr<LM::Frontend::AST::TypeAnnotation>&, const std::string&)> ann_uses =
                    [&](const std::shared_ptr<LM::Frontend::AST::TypeAnnotation>& a, const std::string& tname) -> bool {
                    if (!a) return false;
                    if (!a->isStagedCall && a->typeName == tname) return true;
                    if (ann_uses(a->elementType, tname) || ann_uses(a->keyType, tname) ||
                        ann_uses(a->valueType, tname) || ann_uses(a->returnType, tname)) return true;
                    for (const auto& t : a->tupleTypes) if (ann_uses(t, tname)) return true;
                    for (const auto& fp : a->functionParameters) if (ann_uses(fp.type, tname)) return true;
            for (const auto& t : a->functionParams) if (ann_uses(t, tname)) return true;
                    for (const auto& t : a->unionTypes) if (ann_uses(t, tname)) return true;
                    for (const auto& t : a->stagedCallArgs) if (ann_uses(t, tname)) return true;
                    return false;
                };
                bool has_type_param = false;
                for (size_t pi = 0; pi < frameMethod->parameters.size() && !has_type_param; ++pi) {
                    const auto& p = frameMethod->parameters[pi];
                    if (p.second && !p.second->isStagedCall &&
                        (p.second->typeName == "type" || p.second->typeName == "enum" || p.second->typeName == "frame" ||
                         p.second->typeName == "Comparable" || p.second->typeName == "Equatable")) {
                        has_type_param = true;
                        break;
                    }
                    if (p.second && !p.second->isStagedCall) {
                        if (frameMethod->returnType && ann_uses(frameMethod->returnType, p.first)) { has_type_param = true; break; }
                        for (size_t pj = 0; pj < frameMethod->parameters.size(); ++pj) {
                            if (pj != pi && ann_uses(frameMethod->parameters[pj].second, p.first)) { has_type_param = true; break; }
                        }
                        for (const auto& op : frameMethod->optionalParams) {
                            if (ann_uses(op.second.first, p.first)) { has_type_param = true; break; }
                        }
                    }
                }
                if (has_type_param) {
                    frameMethod->isGenericTemplate = true;
                    const auto& all = scanner.getTokens();
                    for (size_t ti = sig_begin; ti < current && ti < all.size(); ++ti) {
                        const Token& t = all[ti];
                        if (t.type == TokenType::WHITESPACE || t.type == TokenType::NEWLINE ||
                            t.type == TokenType::COMMENT_LINE || t.type == TokenType::COMMENT_BLOCK)
                            continue;
                        frameMethod->templateTokens.push_back(t);
                    }
                    // Definition-time syntax validation for generic methods.
                    validateTemplateSyntax(
                        {Token(TokenType::FRAME, "frame", frameDecl->line),
                         Token(TokenType::IDENTIFIER, "__lymar_tpl_frame", frameDecl->line),
                         Token(TokenType::LEFT_BRACE, "{", frameDecl->line),
                         Token(TokenType::FN, "fn", frameMethod->line),
                         Token(TokenType::IDENTIFIER, "__lymar_tpl_method", frameMethod->line)},
                        frameMethod->templateTokens,
                        {Token(TokenType::RIGHT_BRACE, "}", frameDecl->line)});
                }
            }
            if (frameMethod->name == "init") { frameMethod->isInit = true; frameDecl->init = frameMethod; }
            else if (frameMethod->name == "deinit") { frameMethod->isDeinit = true; frameDecl->deinit = frameMethod; }
            else frameDecl->methods.push_back(frameMethod);
        } else if (match({TokenType::EMBED})) {
            Token embedTypeTok = consume(TokenType::IDENTIFIER, "Expected type name after 'embed'.");
            std::string embedTypeName = embedTypeTok.lexeme;
            while (match({TokenType::DOT})) {
                embedTypeName += "." + consume(TokenType::IDENTIFIER, "Expected identifier after '.' in embed type.").lexeme;
            }
            consume(TokenType::SEMICOLON, "Expected ';' after embed statement.");
            auto embedStmt = std::make_shared<LM::Frontend::AST::EmbedStatement>();
            embedStmt->line = embedTypeTok.line;
            embedStmt->typeName = embedTypeName;
            frameDecl->embeds.push_back(embedStmt);
        } else if (match({TokenType::MIXIN})) {
            Token mixinTok = consume(TokenType::IDENTIFIER, "Expected mixin name after 'mixin'.");
            consume(TokenType::SEMICOLON, "Expected ';' after mixin inclusion.");
            frameDecl->mixins.push_back(mixinTok.lexeme);
        } else if (match({TokenType::VAR}) || match({TokenType::CONST}) || match({TokenType::VAL})) {
            Token varTok = previous();
            bool fieldConst = (varTok.type == TokenType::CONST || varTok.type == TokenType::VAL);
            Token fieldNameTok = consume(TokenType::IDENTIFIER, "Expected field name.");
            auto fieldName = fieldNameTok.lexeme;
            consume(TokenType::COLON, "Expected ':' after field name.");
            auto fieldType = parseTypeAnnotation();
            auto field = std::make_shared<LM::Frontend::AST::FrameField>();
            field->line = fieldNameTok.line > 0 ? fieldNameTok.line : varTok.line;
            field->name = fieldName; field->type = fieldType; field->visibility = visibility; field->isConst = fieldConst;
            if (match({TokenType::EQUAL})) field->defaultValue = expression();
            consume(TokenType::SEMICOLON, "Expected ';' after field declaration.");
            frameDecl->fields.push_back(field);
        } else if (check(TokenType::IDENTIFIER)) {
            // Legacy: bare identifier field. New code should use var/const/val.
            Token fieldName = advance();
            if (check(TokenType::COLON)) {
                advance();
                auto field = std::make_shared<LM::Frontend::AST::FrameField>();
                field->line = fieldName.line;
                field->name = fieldName.lexeme; field->type = parseTypeAnnotation(); field->visibility = visibility;
                if (match({TokenType::EQUAL})) field->defaultValue = expression();
                consume(TokenType::SEMICOLON, "Expected ';' after field declaration.");
                frameDecl->fields.push_back(field);
            } else { 
                error("Expected ':' after field name in frame member declaration."); 
                advance(); // Advance to avoid infinite loop
                break; 
            }
        } else if (isBuiltInType(peek().type)) {
            // Built-in type used as field name - report error and skip entire declaration
            Token typeName = advance();
            error("`" + typeName.lexeme + "` cannot be used as a field name\n\n= reason: `" + typeName.lexeme + "` is a built-in type name in Lymar\n= help: choose a different field name");
            // Skip tokens until we hit semicolon or closing brace
            while (!isAtEnd() && peek().type != TokenType::RIGHT_BRACE && peek().type != TokenType::SEMICOLON) {
                advance();
            }
            // Consume semicolon if present to move past the statement
            if (check(TokenType::SEMICOLON)) advance();
            break;
        } else { 
            error("Expected frame member declaration (field or method)."); 
            // Skip to next statement or closing brace to avoid infinite loop
            while (!isAtEnd() && peek().type != TokenType::RIGHT_BRACE && peek().type != TokenType::SEMICOLON) {
                advance();
            }
            // If we stopped at a semicolon, consume it to move past the statement
            if (check(TokenType::SEMICOLON)) advance();
            break; 
        }
    }
    consume(TokenType::RIGHT_BRACE, "Expected '}' after frame body.");
    if (staged && !hadError()) {
        const auto& all = scanner.getTokens();
        for (size_t ti = body_begin; ti + 1 < current; ++ti) {
            const Token& t = all[ti];
            if (t.type == TokenType::WHITESPACE || t.type == TokenType::NEWLINE ||
                t.type == TokenType::COMMENT_LINE || t.type == TokenType::COMMENT_BLOCK)
                continue;
            frameDecl->templateBodyTokens.push_back(t);
        }
        // Definition-time syntax validation: re-parse the captured member
        // stream as a plain frame body so template syntax errors surface even
        // when the staged frame is never instantiated.
        validateTemplateSyntax(
            {Token(TokenType::FRAME, "frame", frameDecl->line),
             Token(TokenType::IDENTIFIER, "__lymar_tpl_frame", frameDecl->line),
             Token(TokenType::LEFT_BRACE, "{", frameDecl->line)},
            frameDecl->templateBodyTokens,
            {Token(TokenType::RIGHT_BRACE, "}", frameDecl->line)});
    }
    popBlockContext();
    return frameDecl;
}

std::shared_ptr<LM::Frontend::AST::MixinDeclaration> Parser::mixinDeclaration() {
    auto mixinDecl = createNodeWithContext<LM::Frontend::AST::MixinDeclaration>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    mixinDecl->line = previous().line;
    Token name = consume(TokenType::IDENTIFIER, "Expected mixin name.");
    mixinDecl->name = name.lexeme;
    Token leftBrace = consume(TokenType::LEFT_BRACE, "Expected '{' before mixin body.");
    pushBlockContext("mixin", leftBrace);
    while (!check(TokenType::RIGHT_BRACE) && !isAtEnd()) {
        LM::Frontend::AST::VisibilityLevel visibility = LM::Frontend::AST::VisibilityLevel::Private;
        while (check(TokenType::PUB) || check(TokenType::PROT)) {
            if (match({TokenType::PUB})) visibility = LM::Frontend::AST::VisibilityLevel::Public;
            else if (match({TokenType::PROT})) visibility = LM::Frontend::AST::VisibilityLevel::Protected;
        }
        if (match({TokenType::VAR}) || match({TokenType::CONST}) || match({TokenType::VAL})) {
            Token varTok = previous();
            bool fieldConst = (varTok.type == TokenType::CONST || varTok.type == TokenType::VAL);
            Token fieldNameTok = consume(TokenType::IDENTIFIER, "Expected field name.");
            consume(TokenType::COLON, "Expected ':' after field name.");
            auto fieldType = parseTypeAnnotation();
            auto field = std::make_shared<LM::Frontend::AST::FrameField>();
            field->line = fieldNameTok.line > 0 ? fieldNameTok.line : varTok.line;
            field->name = fieldNameTok.lexeme;
            field->type = fieldType;
            field->visibility = visibility;
            field->isConst = fieldConst;
            if (match({TokenType::EQUAL})) field->defaultValue = expression();
            consume(TokenType::SEMICOLON, "Expected ';' after field declaration.");
            mixinDecl->fields.push_back(field);
        } else if (check(TokenType::IDENTIFIER)) {
            Token fieldName = advance();
            if (check(TokenType::COLON)) {
                advance();
                auto field = std::make_shared<LM::Frontend::AST::FrameField>();
                field->line = fieldName.line;
                field->name = fieldName.lexeme;
                field->type = parseTypeAnnotation();
                field->visibility = visibility;
                if (match({TokenType::EQUAL})) field->defaultValue = expression();
                consume(TokenType::SEMICOLON, "Expected ';' after field declaration.");
                mixinDecl->fields.push_back(field);
            } else {
                error("Expected ':' after field name in mixin member declaration.");
                while (!isAtEnd() && peek().type != TokenType::RIGHT_BRACE && peek().type != TokenType::SEMICOLON) advance();
                if (check(TokenType::SEMICOLON)) advance();
                break;
            }
        } else if (match({TokenType::FN})) {
            Token fnTok = previous();
            auto frameMethod = std::make_shared<LM::Frontend::AST::FrameMethod>();
            frameMethod->visibility = visibility;
            Token methodName = consume(TokenType::IDENTIFIER, "Expected method name.");
            frameMethod->line = methodName.line > 0 ? methodName.line : fnTok.line;
            frameMethod->name = methodName.lexeme;
            consume(TokenType::LEFT_PAREN, "Expected '(' after method name.");
            if (!check(TokenType::RIGHT_PAREN)) {
                do {
                    auto paramName = consume(TokenType::IDENTIFIER, "Expected parameter name.").lexeme;
                    consume(TokenType::COLON, "Expected ':' after parameter name.");
                    auto paramType = parseTypeAnnotation();
                    if (match({TokenType::EQUAL})) {
                        std::shared_ptr<LM::Frontend::AST::Expression> defaultValue = expression();
                        frameMethod->optionalParams.push_back({paramName, {paramType, defaultValue}});
                    } else if (paramType && paramType->isOptional) frameMethod->optionalParams.push_back({paramName, {paramType, nullptr}});
                    else frameMethod->parameters.push_back({paramName, paramType});
                } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN));
            }
            consume(TokenType::RIGHT_PAREN, "Expected ')' after parameters.");
            if (match({TokenType::COLON})) frameMethod->returnType = parseTypeAnnotation();
            consume(TokenType::LEFT_BRACE, "Expected '{' before method body.");
            frameMethod->body = block();
            mixinDecl->methods.push_back(frameMethod);
        } else {
            error("Expected field or method declaration in mixin body.");
            while (!isAtEnd() && peek().type != TokenType::RIGHT_BRACE && peek().type != TokenType::SEMICOLON) advance();
            if (check(TokenType::SEMICOLON)) advance();
            break;
        }
    }
    consume(TokenType::RIGHT_BRACE, "Expected '}' after mixin body.");
    popBlockContext();
    return mixinDecl;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::parallelStatement() {
    auto stmt = createNodeWithContext<LM::Frontend::AST::ParallelStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    stmt->line = previous().line;
    stmt->cores = "auto"; stmt->timeout = "0"; stmt->grace = "0"; stmt->on_error = "stop";
    std::string dummy_channel, dummy_mode, dummy_onError, dummy_onTimeout, dummy_order;
    parseConcurrencyParams(dummy_channel, dummy_mode, stmt->cores, stmt->on_error, stmt->timeout, stmt->grace, dummy_onTimeout, dummy_order);
    consume(TokenType::LEFT_BRACE, "Expected '{' after 'parallel'.");
    in_concurrent_block = true; stmt->body = block(); in_concurrent_block = false;
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::concurrentStatement() {
    auto stmt = createNodeWithContext<LM::Frontend::AST::ConcurrentStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    stmt->line = previous().line;
    stmt->channel = ""; stmt->channelParam = ""; stmt->mode = "batch"; stmt->cores = "auto"; stmt->onError = "stop"; stmt->timeout = "0"; stmt->grace = "0"; stmt->onTimeout = "partial"; stmt->order = "Strict";
    parseConcurrencyParams(stmt->channel, stmt->mode, stmt->cores, stmt->onError, stmt->timeout, stmt->grace, stmt->onTimeout, stmt->order);
    if (!stmt->channel.empty()) stmt->channelParam = "ch";
    consume(TokenType::LEFT_BRACE, "Expected '{' after 'concurrent'.");
    in_concurrent_block = true; stmt->body = block(); in_concurrent_block = false;
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::taskStatement() {
    auto stmt = std::make_shared<LM::Frontend::AST::TaskStatement>();
    stmt->line = peek().line;
    consume(TokenType::LEFT_PAREN, "Expected '(' after 'task'.");
    // The 'name in' part is optional. Parse an expression; if 'in' follows,
    // treat the parsed expression as the loop variable (must be an identifier)
    // and parse a second expression for the iterable. Otherwise the first
    // expression is the iterable.
    if (!check(TokenType::RIGHT_PAREN)) {
        size_t saved = current;
        if (check(TokenType::IDENTIFIER)) {
            Token ident = advance();
            if (match({TokenType::IN})) {
                stmt->loopVar = ident.lexeme;
                stmt->iterable = expression();
            } else {
                current = saved;
                stmt->iterable = expression();
            }
        } else {
            stmt->iterable = expression();
        }
    }
    consume(TokenType::RIGHT_PAREN, "Expected ')' after task arguments.");
    consume(TokenType::LEFT_BRACE, "Expected '{' before task body.");
    stmt->body = block();
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::workerStatement() {
    auto stmt = std::make_shared<LM::Frontend::AST::WorkerStatement>();
    stmt->line = peek().line;
    consume(TokenType::LEFT_PAREN, "Expected '(' after 'worker'.");
    // Optional 'param in iterable' form; if 'in' is absent, the parsed
    // expression is the channel/iterable itself.
    if (!check(TokenType::RIGHT_PAREN)) {
        if (check(TokenType::IDENTIFIER)) {
            Token firstIdent = advance();
            if (match({TokenType::IN, TokenType::FROM})) {
                stmt->paramName = firstIdent.lexeme;
                stmt->param = stmt->paramName;
                stmt->iterable = expression();
            } else {
                // No 'in' — firstIdent is the parameter name!
                stmt->paramName = firstIdent.lexeme;
                stmt->param = stmt->paramName;
                stmt->iterable = nullptr; // Uses the default channel
            }
        } else {
            stmt->iterable = expression();
        }
    }
    consume(TokenType::RIGHT_PAREN, "Expected ')' after worker arguments.");
    consume(TokenType::LEFT_BRACE, "Expected '{' before worker body.");
    stmt->body = block();
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::importStatement() {
    auto stmt = std::make_shared<LM::Frontend::AST::ImportStatement>();
    stmt->line = previous().line;
    if (isIdentifierLike(peek())) {
        stmt->modulePath = advance().lexeme;
        while (match({TokenType::DOT})) {
            if (isIdentifierLike(peek())) stmt->modulePath += "." + advance().lexeme;
            else { error("Expected module path component."); return nullptr; }
        }
    } else if (match({TokenType::STRING})) {
        // Bare string literal path: import "c:header.h" ...
        stmt->isStringLiteralPath = true;
        std::string raw = previous().lexeme;
        if (raw.size() >= 2 && (raw.front() == '"' || raw.front() == '\'') && raw.front() == raw.back()) {
            raw = raw.substr(1, raw.size() - 2);
        }
        stmt->modulePath = raw;
    } else if (match({TokenType::LEFT_PAREN})) {
        stmt->isStringLiteralPath = true;
        std::string raw = consume(TokenType::STRING, "Expected string literal for module path.").lexeme;
        if (raw.size() >= 2 && (raw.front() == '"' || raw.front() == '\'') && raw.front() == raw.back()) {
            raw = raw.substr(1, raw.size() - 2);
        }
        stmt->modulePath = raw;
        consume(TokenType::RIGHT_PAREN, "Expected ')' after module path string.");
    } else { error("Expected module path or string literal after 'import'."); return nullptr; }
    // Optional `from "<library>"` clause (used by c: scheme)
    if (match({TokenType::FROM})) {
        std::string rawlib = consume(TokenType::STRING, "Expected library path after 'from' in import.").lexeme;
        if (rawlib.size() >= 2 && (rawlib.front() == '"' || rawlib.front() == '\'') && rawlib.front() == rawlib.back()) {
            rawlib = rawlib.substr(1, rawlib.size() - 2);
        }
        stmt->fromLibrary = rawlib;
    }
    if (match({TokenType::AS})) {
        if (isIdentifierLike(peek())) stmt->alias = advance().lexeme;
        else { error("Expected alias name."); return nullptr; }
    }
    // Filter: show/hide keyword form, or brace-select sugar { IDENT, ... }
    if (match({TokenType::LEFT_BRACE})) {
        // Brace-select: import std.collections { List, Map };
        LM::Frontend::AST::ImportFilter filter;
        filter.type = LM::Frontend::AST::ImportFilterType::Show;
        if (!check(TokenType::RIGHT_BRACE)) {
            do {
                if (isIdentifierLike(peek())) {
                    std::string id_name = advance().lexeme;
                    filter.identifiers.push_back(id_name);
                    if (match({TokenType::AS})) {
                        if (isIdentifierLike(peek())) {
                            filter.renames[id_name] = advance().lexeme;
                        } else {
                            error("Expected alias identifier after 'as' in import selection list.");
                            return nullptr;
                        }
                    }
                }
                else { error("Expected identifier in import selection list."); return nullptr; }
            } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_BRACE));
        }
        consume(TokenType::RIGHT_BRACE, "Expected '}' after import selection list.");
        stmt->filter = filter;
    } else if (match({TokenType::SHOW, TokenType::HIDE})) {
        LM::Frontend::AST::ImportFilter filter;
        filter.type = previous().type == TokenType::SHOW ? LM::Frontend::AST::ImportFilterType::Show : LM::Frontend::AST::ImportFilterType::Hide;
        do {
            if (isIdentifierLike(peek())) {
                std::string id_name = advance().lexeme;
                filter.identifiers.push_back(id_name);
                if (filter.type == LM::Frontend::AST::ImportFilterType::Show && match({TokenType::AS})) {
                    if (isIdentifierLike(peek())) {
                        filter.renames[id_name] = advance().lexeme;
                    } else {
                        error("Expected alias identifier after 'as' in show list.");
                        return nullptr;
                    }
                }
            }
            else { error("Expected identifier in filter list."); return nullptr; }
        } while (match({TokenType::COMMA}));
        stmt->filter = filter;
    }
    match({TokenType::SEMICOLON});
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::EnumDeclaration> Parser::enumDeclaration() {
    auto enumDecl = std::make_shared<LM::Frontend::AST::EnumDeclaration>();
    enumDecl->line = previous().line;
    Token name = consume(TokenType::IDENTIFIER, "Expected enum name.");
    enumDecl->name = name.lexeme;
    consume(TokenType::LEFT_BRACE, "Expected '{' before enum body.");
    if (!check(TokenType::RIGHT_BRACE)) {
        do {
            std::string variantName = consume(TokenType::IDENTIFIER, "Expected variant name.").lexeme;
            std::vector<std::shared_ptr<LM::Frontend::AST::TypeAnnotation>> variantTypes;
            if (match({TokenType::LEFT_PAREN})) {
                if (!check(TokenType::RIGHT_PAREN)) {
                    do {
                        variantTypes.push_back(parseTypeAnnotation());
                    } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_PAREN));
                }
                consume(TokenType::RIGHT_PAREN, "Expected ')' after variant types.");
            }
            enumDecl->variants.push_back({variantName, variantTypes});
        } while (match({TokenType::COMMA}) && !check(TokenType::RIGHT_BRACE));
    }
    consume(TokenType::RIGHT_BRACE, "Expected '}' after enum body.");
    return enumDecl;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::matchStatement() {
    auto stmt = createNodeWithContext<LM::Frontend::AST::MatchStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    stmt->line = previous().line;
    consume(TokenType::LEFT_PAREN, "Expected '(' after 'match'.");
    stmt->value = expression();
    consume(TokenType::RIGHT_PAREN, "Expected ')' after match value.");
    Token leftBrace = consume(TokenType::LEFT_BRACE, "Expected '{' before match cases.");
    
    pushBlockContext("match", leftBrace);
    
    int max_cases = 1000; // Prevent infinite loop
    int case_count = 0;
    while (!check(TokenType::RIGHT_BRACE) && !isAtEnd()) {
        if (case_count >= max_cases) {
            error("Too many match cases (possible infinite loop)", false);
            break;
        }
        case_count++;
        skipTrivia();
        LM::Frontend::AST::MatchCase matchCase;
        matchCase.pattern = parsePattern();
        if (match({TokenType::WHERE})) matchCase.guard = expression();
        skipTrivia();
        consume(TokenType::ARROW, "Expected '=>' after match pattern.");
        // Handle match case body - can be a block { ... } or a statement / expression
        if (match({TokenType::LEFT_BRACE})) {
            matchCase.body = block();
        } else if (match({TokenType::RETURN})) {
            auto returnStmt = std::make_shared<LM::Frontend::AST::ReturnStatement>();
            returnStmt->line = previous().line;
            if (!check(TokenType::SEMICOLON) && !check(TokenType::COMMA) && !check(TokenType::RIGHT_BRACE)) {
                returnStmt->value = expression();
            }
            matchCase.body = returnStmt;
        } else if (match({TokenType::BREAK})) {
            auto breakStmt = std::make_shared<LM::Frontend::AST::BreakStatement>();
            breakStmt->line = previous().line;
            matchCase.body = breakStmt;
        } else if (match({TokenType::CONTINUE})) {
            auto continueStmt = std::make_shared<LM::Frontend::AST::ContinueStatement>();
            continueStmt->line = previous().line;
            matchCase.body = continueStmt;
        } else {
            // Handle expressions in match cases without requiring semicolons
            auto exprStmt = createNodeWithContext<LM::Frontend::AST::ExprStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
            exprStmt->line = peek().line;
            exprStmt->expression = expression();
            matchCase.body = exprStmt;
        }
        // Push the case BEFORE checking for trailing comma — the old code
        // dropped the last case when a trailing comma preceded the closing brace.
        stmt->cases.push_back(matchCase);
        // Match cases are separated by optional commas
        match({TokenType::COMMA});
        if (check(TokenType::RIGHT_BRACE)) {
            break;
        }
    }
    
    popBlockContext();
    skipTrivia();
    consume(TokenType::RIGHT_BRACE, "Expected '}' after match cases.");
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::traitDeclaration(bool is_staged) {
    auto traitDecl = std::make_shared<LM::Frontend::AST::TraitDeclaration>();
    traitDecl->line = previous().line;
    traitDecl->isStaged = is_staged;
    // 'open' is no longer a keyword; treat as identifier for backward compat.
    if (check(TokenType::IDENTIFIER) && peek().lexeme == "open") {
        advance();
        traitDecl->isOpen = true;
    }
    Token name = consume(TokenType::IDENTIFIER, "Expected trait name.");
    traitDecl->name = name.lexeme;
    if (is_staged && match({TokenType::LEFT_PAREN})) {
        if (!check(TokenType::RIGHT_PAREN)) {
            do {
                Token paramTok = consume(TokenType::IDENTIFIER, "Expected staged trait parameter name.");
                consume(TokenType::COLON, "Expected ':' after staged trait parameter name.");
                auto bound = parseTypeAnnotation();
                traitDecl->templateParams.push_back({paramTok.lexeme, bound});
            } while (match({TokenType::COMMA}));
        }
        consume(TokenType::RIGHT_PAREN, "Expected ')' after staged trait parameters.");
    }
    if (match({TokenType::COLON})) {
        do {
            Token parentName = consume(TokenType::IDENTIFIER, "Expected parent trait name.");
            traitDecl->extends.push_back(parentName.lexeme);
        } while (match({TokenType::COMMA}));
    }
    consume(TokenType::LEFT_BRACE, "Expected '{' before trait body.");
    if (is_staged) {
        int braceDepth = 1;
        while (!isAtEnd() && braceDepth > 0) {
            Token tok = advance();
            if (tok.type == TokenType::LEFT_BRACE) {
                ++braceDepth;
                traitDecl->templateBodyTokens.push_back(tok);
            } else if (tok.type == TokenType::RIGHT_BRACE) {
                --braceDepth;
                if (braceDepth > 0) traitDecl->templateBodyTokens.push_back(tok);
            } else {
                traitDecl->templateBodyTokens.push_back(tok);
            }
        }
        // Definition-time syntax validation: the staged trait body was
        // captured as raw tokens, so re-parse it as a plain trait body to
        // reject syntax errors even when the template is never instantiated.
        validateTemplateSyntax(
            {Token(TokenType::TRAIT, "trait", traitDecl->line),
             Token(TokenType::IDENTIFIER, "__lymar_tpl_trait", traitDecl->line),
             Token(TokenType::LEFT_BRACE, "{", traitDecl->line)},
            traitDecl->templateBodyTokens,
            {Token(TokenType::RIGHT_BRACE, "}", traitDecl->line)});
        return traitDecl;
    }
    while (!check(TokenType::RIGHT_BRACE) && !isAtEnd()) {
        if (match({TokenType::FN})) {
            auto method = std::make_shared<LM::Frontend::AST::FunctionDeclaration>();
            method->line = previous().line;
            Token name = consume(TokenType::IDENTIFIER, "Expected method name.");
            method->name = name.lexeme;
            consume(TokenType::LEFT_PAREN, "Expected '(' after method name.");
            if (!check(TokenType::RIGHT_PAREN)) {
                do {
                    auto paramName = consume(TokenType::IDENTIFIER, "Expected parameter name.").lexeme;
                    consume(TokenType::COLON, "Expected ':' after parameter name.");
                    auto paramType = parseTypeAnnotation();
                    method->params.push_back({paramName, paramType});
                } while (match({TokenType::COMMA}));
            }
            consume(TokenType::RIGHT_PAREN, "Expected ')' after parameters.");
            if (match({TokenType::COLON})) method->returnType = parseTypeAnnotation();
            if (match({TokenType::SEMICOLON})) {
                method->body = std::make_shared<LM::Frontend::AST::BlockStatement>();
                method->body->line = method->line;
            } else {
                consume(TokenType::LEFT_BRACE, "Expected '{' or ';' after method declaration.");
                method->body = block();
            }
            traitDecl->methods.push_back(method);
        } else {
            error("Expected method declaration in trait.");
            break;
        }
    }
    consume(TokenType::RIGHT_BRACE, "Expected '}' after trait body.");
    return traitDecl;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::moduleDeclaration() {
    auto moduleDecl = std::make_shared<LM::Frontend::AST::ModuleDeclaration>();
    moduleDecl->line = previous().line;
    Token name = consume(TokenType::IDENTIFIER, "Expected module name.");
    moduleDecl->name = name.lexeme;
    consume(TokenType::LEFT_BRACE, "Expected '{' before module body.");
    while (!check(TokenType::RIGHT_BRACE) && !isAtEnd()) {
        // Module members use pub/prot visibility (private by default).
        LM::Frontend::AST::VisibilityLevel memberVisibility = LM::Frontend::AST::VisibilityLevel::Private;
        while (check(TokenType::PUB) || check(TokenType::PROT)) {
            if (match({TokenType::PUB})) memberVisibility = LM::Frontend::AST::VisibilityLevel::Public;
            else if (match({TokenType::PROT})) memberVisibility = LM::Frontend::AST::VisibilityLevel::Protected;
        }
        auto member = declaration();
        if (member) {
            member->visibility = memberVisibility;
            if (memberVisibility == LM::Frontend::AST::VisibilityLevel::Public) moduleDecl->publicMembers.push_back(member);
            else if (memberVisibility == LM::Frontend::AST::VisibilityLevel::Protected) moduleDecl->protectedMembers.push_back(member);
            else moduleDecl->privateMembers.push_back(member);
        }
    }
    consume(TokenType::RIGHT_BRACE, "Expected '}' after module body.");
    return moduleDecl;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::iterStatement() {
    auto stmt = createNodeWithContext<LM::Frontend::AST::IterStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    Token iterToken = previous();
    stmt->line = iterToken.line;
    CST::Node* iterCSTNode = nullptr;
    if (cstMode && !cstContextStack.empty()) {
        iterCSTNode = cstContextStack.top();
        if (iterCSTNode && iterCSTNode->kind == CST::NodeKind::ITER_STATEMENT) {
            iterCSTNode->setDescription("iter statement");
            iterCSTNode->addToken(iterToken);
        }
    }
    Token leftParen = consumeWithTrivia(TokenType::LEFT_PAREN, "Expected '(' after 'iter'.");
    if (cstMode && iterCSTNode) iterCSTNode->addToken(leftParen);
    if (match({TokenType::VAR})) {
        Token varToken = previous();
        if (cstMode && iterCSTNode) iterCSTNode->addToken(varToken);
        Token name = consumeWithTrivia(TokenType::IDENTIFIER, "Expected variable name.");
        stmt->loopVars.push_back(name.lexeme);
        if (cstMode && iterCSTNode) iterCSTNode->addToken(name);
        if (match({TokenType::COMMA})) {
            Token comma = previous();
            if (cstMode && iterCSTNode) iterCSTNode->addToken(comma);
            Token secondVar = consumeWithTrivia(TokenType::IDENTIFIER, "Expected second variable name after comma.");
            stmt->loopVars.push_back(secondVar.lexeme);
            if (cstMode && iterCSTNode) iterCSTNode->addToken(secondVar);
        }
        Token inToken = consumeWithTrivia(TokenType::IN, "Expected 'in' after loop variables.");
        if (cstMode && iterCSTNode) iterCSTNode->addToken(inToken);
        size_t iterableStart = current;
        stmt->iterable = expression();
        size_t iterableEnd = current;
        if (cstMode && iterCSTNode) {
            for (size_t i = iterableStart; i < iterableEnd && i < scanner.getTokens().size(); i++) iterCSTNode->addToken(scanner.getTokens()[i]);
        }
    } else if (match({TokenType::IDENTIFIER})) {
        Token firstVarToken = previous();
        stmt->loopVars.push_back(firstVarToken.lexeme);
        if (cstMode && iterCSTNode) iterCSTNode->addToken(firstVarToken);
        if (match({TokenType::COMMA})) {
            Token comma = previous();
            if (cstMode && iterCSTNode) iterCSTNode->addToken(comma);
            Token secondVar = consumeWithTrivia(TokenType::IDENTIFIER, "Expected second variable name after comma.");
            stmt->loopVars.push_back(secondVar.lexeme);
            if (cstMode && iterCSTNode) iterCSTNode->addToken(secondVar);
            Token inToken = consumeWithTrivia(TokenType::IN, "Expected 'in' after loop variables.");
            if (cstMode && iterCSTNode) iterCSTNode->addToken(inToken);
            size_t iterableStart = current;
            stmt->iterable = expression();
            size_t iterableEnd = current;
            if (cstMode && iterCSTNode) {
                for (size_t i = iterableStart; i < iterableEnd && i < scanner.getTokens().size(); i++) iterCSTNode->addToken(scanner.getTokens()[i]);
            }
        } else if (match({TokenType::IN})) {
            Token inToken = previous();
            if (cstMode && iterCSTNode) iterCSTNode->addToken(inToken);
            size_t iterableStart = current;
            stmt->iterable = expression();
            size_t iterableEnd = current;
            if (cstMode && iterCSTNode) {
                for (size_t i = iterableStart; i < iterableEnd && i < scanner.getTokens().size(); i++) iterCSTNode->addToken(scanner.getTokens()[i]);
            }
        } else error("Expected 'in' after loop variable.");
    } else error("Expected variable name or identifier after 'iter ('.");
    Token rightParen = consumeWithTrivia(TokenType::RIGHT_PAREN, "Expected ')' after iter clauses.");
    if (cstMode && iterCSTNode) iterCSTNode->addToken(rightParen);
    stmt->body = parseStatementWithContext("iter", iterToken);
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::breakStatement() {
    auto stmt = std::make_shared<LM::Frontend::AST::BreakStatement>();
    stmt->line = previous().line;
    consume(TokenType::SEMICOLON, "Expected ';' after 'break'.");
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::continueStatement() {
    auto stmt = std::make_shared<LM::Frontend::AST::ContinueStatement>();
    stmt->line = previous().line;
    consume(TokenType::SEMICOLON, "Expected ';' after 'continue'.");
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::unsafeBlock() {
    auto stmt = std::make_shared<LM::Frontend::AST::UnsafeStatement>();
    stmt->line = previous().line;
    consume(TokenType::LEFT_BRACE, "Expected '{' after 'unsafe'.");
    stmt->body = block();
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::contractStatement() {
    auto stmt = createNodeWithContext<LM::Frontend::AST::ContractStatement>();
    auto cstGuard = CSTContextGuard(this, lastContainerCSTNode);
    stmt->line = previous().line;
    consume(TokenType::LEFT_PAREN, "Expected '(' after 'contract'.");
    stmt->condition = expression();
    if (match({TokenType::COMMA})) {
        if (match({TokenType::STRING})) {
            auto literalExpr = std::make_shared<LM::Frontend::AST::LiteralExpr>();
            literalExpr->line = previous().line;
            literalExpr->value = previous().lexeme;
            stmt->message = literalExpr;
        } else stmt->message = expression();
    }
    consume(TokenType::RIGHT_PAREN, "Expected ')' after contract condition.");
    consume(TokenType::SEMICOLON, "Expected ';' after contract statement.");
    return stmt;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::stagedStatement() {
    auto stmt = std::make_shared<LM::Frontend::AST::StagedStatement>();
    stmt->line = previous().line;
    if (check(TokenType::LEFT_BRACE)) {
        consume(TokenType::LEFT_BRACE, "Expected '{' after 'staged'.");
        auto blockStmt = block();
        stmt->block = blockStmt;
        auto stagedBlock = std::make_shared<LM::Frontend::AST::StagedBlockStatement>();
        stagedBlock->line = stmt->line;
        stagedBlock->body = blockStmt;
        return stagedBlock;
    } else if (check(TokenType::FN) || check(TokenType::VAR) || check(TokenType::VAL) || check(TokenType::CONST)) {
        stmt->declaration = declaration();
        return stmt;
    } else {
        stmt->expression = expression();
        match({TokenType::SEMICOLON});
        return stmt;
    }
}

void Parser::pushBlockContext(const std::string& blockType, const Token& startToken) {
    LM::Error::BlockContext context(blockType, startToken.line, startToken.start, startToken.lexeme);
    blockStack.push(context);
}

void Parser::popBlockContext() {
    if (!blockStack.empty()) blockStack.pop();
}

std::optional<LM::Error::BlockContext> Parser::getCurrentBlockContext() const {
    if (blockStack.empty()) return std::nullopt;
    return blockStack.top();
}

std::string Parser::generateCausedByMessage(const LM::Error::BlockContext& context) const {
    std::string message = "Caused by: Unterminated " + context.blockType + " starting at line " + std::to_string(context.startLine) + ":";
    message += "\n" + std::to_string(context.startLine) + " | " + context.startLexeme;
    if (context.blockType == "function" || context.blockType == "frame") message += " - unclosed " + context.blockType + " starts here";
    else message += " - unclosed block starts here";
    return message;
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::parseStatementWithContext(const std::string& blockType, const Token& contextToken) {
    if (check(TokenType::LEFT_BRACE)) {
        pushBlockContext(blockType, contextToken);
        auto stmt = statement();
        popBlockContext();
        return stmt;
    } else return statement();
}

std::shared_ptr<LM::Frontend::AST::Statement> Parser::typeDeclaration() {
    auto typeDecl = std::make_shared<LM::Frontend::AST::TypeDeclaration>();
    typeDecl->line = previous().line;
    Token name = consume(TokenType::IDENTIFIER, "Expected type name.");
    typeDecl->name = name.lexeme;
    consume(TokenType::EQUAL, "Expected '=' after type name.");
    if (match({TokenType::LEFT_BRACKET})) {
        auto listType = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
        listType->typeName = "list"; listType->isList = true;
        if (!check(TokenType::RIGHT_BRACKET)) listType->elementType = parseTypeAnnotation();
        else {
            auto anyType = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
            anyType->typeName = "any"; anyType->isPrimitive = true;
            listType->elementType = anyType;
        }
        consume(TokenType::RIGHT_BRACKET, "Expected ']' after list element type.");
        typeDecl->type = listType;
    } else if (match({TokenType::LEFT_BRACE})) {
        size_t savedCurrent = current; bool isDictionary = false;
        if (check(TokenType::IDENTIFIER) || isPrimitiveType(peek().type)) {
            Token firstToken = peek(); advance();
            if (match({TokenType::COLON})) {
                if (check(TokenType::IDENTIFIER) || isPrimitiveType(peek().type) || check(TokenType::LEFT_BRACKET) || check(TokenType::LEFT_BRACE)) {
                    if (isPrimitiveType(firstToken.type) || (firstToken.type == TokenType::IDENTIFIER && isKnownTypeName(firstToken.lexeme))) isDictionary = true;
                }
            }
        }
        current = savedCurrent;
        if (isDictionary) {
            auto dictType = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
            dictType->typeName = "dict"; dictType->isDict = true;
            Token keyToken = advance(); auto keyType = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
            if (isPrimitiveType(keyToken.type)) { keyType->typeName = tokenTypeToString(keyToken.type); keyType->isPrimitive = true; }
            else if (keyToken.lexeme == "any") { keyType->typeName = "any"; keyType->isPrimitive = true; }
            else if (keyToken.lexeme == "int") { keyType->typeName = "int"; keyType->isPrimitive = true; }
            else if (keyToken.lexeme == "str") { keyType->typeName = "str"; keyType->isPrimitive = true; }
            else { keyType->typeName = keyToken.lexeme; keyType->isUserDefined = true; }
            consume(TokenType::COLON, "Expected ':' in dictionary type.");
            dictType->keyType = keyType; dictType->valueType = parseTypeAnnotation();
            consume(TokenType::RIGHT_BRACE, "Expected '}' after dictionary type.");
            typeDecl->type = dictType;
        } else {
            auto structType = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
            structType->typeName = "struct"; structType->isStructural = true;
            while (!check(TokenType::RIGHT_BRACE) && !isAtEnd()) {
                if (match({TokenType::ELLIPSIS})) {
                    structType->hasRest = true;
                    if (check(TokenType::IDENTIFIER)) {
                        std::string baseRecordName = consume(TokenType::IDENTIFIER, "Expected base record name after '...'.").lexeme;
                        if (structType->baseRecord.empty()) structType->baseRecord = baseRecordName;
                        structType->baseRecords.push_back(baseRecordName);
                    }
                    if (check(TokenType::COMMA)) { consume(TokenType::COMMA, "Expected ',' after rest parameter."); continue; }
                    else if (check(TokenType::RIGHT_BRACE)) break;
                    else error("Expected ',' or '}' after rest parameter.");
                }
                std::string fieldName;
                if (check(TokenType::IDENTIFIER)) fieldName = consume(TokenType::IDENTIFIER, "Expected field name.").lexeme;
                else if (check(TokenType::STRING)) {
                    Token stringToken = consume(TokenType::STRING, "Expected field name.");
                    fieldName = stringToken.lexeme;
                    if (fieldName.size() >= 2 && (fieldName[0] == '"' || fieldName[0] == '\'') && (fieldName[fieldName.size()-1] == '"' || fieldName[fieldName.size()-1] == '\'')) fieldName = fieldName.substr(1, fieldName.size() - 2);
                } else { error("Expected field name."); return typeDecl; }
                consume(TokenType::COLON, "Expected ':' after field name.");
                structType->structuralFields.push_back({fieldName, parseTypeAnnotation()});
                if (!check(TokenType::RIGHT_BRACE)) match({TokenType::COMMA});
            }
            consume(TokenType::RIGHT_BRACE, "Expected '}' after structural type.");
            typeDecl->type = structType;
        }
    } else if (check(TokenType::IDENTIFIER) || isPrimitiveType(peek().type) || check(TokenType::FN) || check(TokenType::FUNCTION_TYPE)) {
        auto firstType = parseTypeAnnotation();
        if (match({TokenType::PIPE})) {
            auto unionType = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
            unionType->typeName = "union"; unionType->isUnion = true; unionType->unionTypes.push_back(firstType);
            do { unionType->unionTypes.push_back(parseTypeAnnotation()); } while (match({TokenType::PIPE}));
            typeDecl->type = unionType;
        } else if (match({TokenType::AND})) {
            auto intersectionType = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
            intersectionType->typeName = "intersection"; intersectionType->isIntersection = true; intersectionType->unionTypes.push_back(firstType);
            do { intersectionType->unionTypes.push_back(parseTypeAnnotation()); } while (match({TokenType::AND}));
            typeDecl->type = intersectionType;
        } else if (match({TokenType::WHERE})) {
            firstType->isRefined = true; firstType->refinementCondition = expression(); typeDecl->type = firstType;
        } else typeDecl->type = firstType;
    } else if (match({TokenType::NIL})) {
        auto nilType = std::make_shared<LM::Frontend::AST::TypeAnnotation>();
        nilType->typeName = "nil"; nilType->isPrimitive = true; typeDecl->type = nilType;
    } else error("Expected type definition after '='.");
    consume(TokenType::SEMICOLON, "Expected ';' after type declaration.");
    return typeDecl;
}
