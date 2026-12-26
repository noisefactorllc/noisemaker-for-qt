#include "parser.h"

#include "ast.h"
#include "diagnostics.h"
#include "tokens.h"

#include <QRegularExpression>
#include <QSet>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <utility>

namespace nm {

namespace {

// PARITY-CRITICAL behaviors replicated exactly from the reference
// shaders/src/lang/parser.js (source of truth), cross-checked against
// td/noisemaker/compiler/lang/parser.py and
// godot/addons/noisemaker/compiler/lang/parser.gd, and spot-verified
// against the reference oracle (NM_REFERENCE_ROOT tools/dump-ast.mjs) for
// every hazard called out below -- see task report "hazards encountered":
//   - Numeric +-*/ are CONSTANT-FOLDED at parse time in double,
//     left-to-right within a precedence level; operands MUST be Number
//     literals (else "Expected number"). Math.PI = 3.141592653589793.
//   - HEX color: int(pair,16)/255 in double; 3-digit char duplication;
//     alpha default 1.0; 8-digit form's alpha is the 4th pair / 255.
//   - Special-form transforms in this exact order: from, osc (4-way
//     heuristic), midi, audio, read, read3d.
//   - `search` mandatory + position-restricted (only before any other
//     statement); `render` terminates the program's statement loop
//     entirely (so the reference's "Duplicate render()" check is
//     unreachable dead code -- ported anyway for fidelity, but verified
//     via the oracle that two `render()` calls in one program instead
//     hits "Expected end of input").
//   - A DOTTED name immediately followed (across 1+ member segments) by a
//     call is ALWAYS routed through parseChain/parseCall, which then
//     unconditionally expects LPAREN right after the identifier: exactly
//     one dot before the call -> explicit "inline namespace syntax ...
//     is not allowed"; two or more dots before the call -> the generic
//     "Expect '('" (this second case is a reference bug-for-bug, verified
//     against the oracle: `foo.bar.baz()` throws "Expect '(' at line 1
//     col 4", NOT a namespace error and NOT a successful Member parse).
//   - Comments are legal ONLY where the reference explicitly calls
//     collectComments(): between top-level program statements, around
//     the '.' in a chain, and before each subchain-body element. A
//     comment immediately before a statement INSIDE an if/elif/else
//     block is a syntax error (verified against the oracle).
//   - JS falsy-OR quirk: subchain `name`/`id` use `kwargs.x?.value ||
//     null`, so an explicitly EMPTY STRING value also collapses to JSON
//     null, not "" (verified against the oracle) -- do not "fix" this.
//   - Read.surface / Read3D.tex3d are OMITTED entirely (no key at all)
//     when unresolved, matching the reference's bare `surface: surface`
//     / `tex3d: tex3d` (no `|| null` fallback) -- but Read3D.geo DOES
//     have `|| null` in the reference and is therefore ALWAYS present,
//     verified against the oracle for bare `read()` / `read3d()`.
//   - `search`'s VALID_NAMESPACES is the reference's frozen BUILT-IN set
//     (shaders/src/runtime/tags.js _builtinDescriptors) in declaration
//     order -- dump-ast.mjs only imports lexer.js+parser.js, so no effect
//     module ever calls registerNamespace() in the oracle's process, and
//     this exact 10-name list is all that is ever valid there (matches
//     godot/addons/noisemaker/compiler/lang/tags.gd's hard-coded list).

const QStringList& validNamespaces() {
    static const QStringList list = {
        QStringLiteral("io"),      QStringLiteral("classicNoisedeck"), QStringLiteral("synth"),
        QStringLiteral("mixer"),   QStringLiteral("filter"),           QStringLiteral("render"),
        QStringLiteral("points"),  QStringLiteral("synth3d"),          QStringLiteral("filter3d"),
        QStringLiteral("user"),
    };
    return list;
}

bool isValidNamespaceName(const QString& ns) {
    return validNamespaces().contains(ns);
}

// Token types that can begin an expression (reference exprStartTokens).
const QSet<QString>& exprStartTokens() {
    static const QSet<QString> s = {
        TokenType::PLUS,       TokenType::MINUS,     TokenType::NUMBER,     TokenType::HEX,
        TokenType::FUNC,       TokenType::STRING,    TokenType::IDENT,      TokenType::OUTPUT_REF,
        TokenType::SOURCE_REF, TokenType::VOL_REF,   TokenType::GEO_REF,    TokenType::MESH_REF,
        TokenType::XYZ_REF,    TokenType::VEL_REF,   TokenType::RGBA_REF,   TokenType::LPAREN,
        TokenType::LBRACKET,   TokenType::TRUE,      TokenType::FALSE,
    };
    return s;
}

// Token types allowed as segments inside a dotted member/enum path
// (reference memberTokenTypes).
const QSet<QString>& memberTokenTypes() {
    static const QSet<QString> s = {
        TokenType::IDENT,   TokenType::SOURCE_REF, TokenType::OUTPUT_REF, TokenType::VOL_REF,
        TokenType::GEO_REF, TokenType::MESH_REF,   TokenType::XYZ_REF,    TokenType::VEL_REF,
        TokenType::RGBA_REF, TokenType::LET,       TokenType::RENDER,     TokenType::TRUE,
        TokenType::FALSE,   TokenType::IF,         TokenType::ELIF,       TokenType::ELSE,
        TokenType::BREAK,   TokenType::CONTINUE,   TokenType::RETURN,     TokenType::WRITE,
        TokenType::WRITE3D, TokenType::SUBCHAIN,
    };
    return s;
}

// Token types usable as a namespace identifier in a search directive
// (reference namespaceTokenTypes -- keywords are valid namespace names).
const QSet<QString>& namespaceTokenTypes() {
    static const QSet<QString> s = {
        TokenType::IDENT,  TokenType::RENDER,   TokenType::WRITE,    TokenType::WRITE3D,
        TokenType::TRUE,   TokenType::FALSE,    TokenType::IF,       TokenType::ELIF,
        TokenType::ELSE,   TokenType::BREAK,    TokenType::CONTINUE, TokenType::RETURN,
    };
    return s;
}

QJsonValue stripPrivatePos(const QJsonValue& val) {
    // The reference's parser-authored private state is non-enumerable, so
    // JSON.stringify and object spread both drop it. This port stores those
    // fields as "_"-prefixed keys (see ast.h stripPrivateCompilerKeys for the
    // per-key contract) and strips them here, at nm::parse's public boundary.
    return stripPrivateCompilerKeys(val);
}

// Process-wide Ident identity (see refNode). Private IDs have no order
// contract and are never visible in a dump.
qint64 nextIdentNodeId() {
    static std::atomic<qint64> counter{1};
    return counter.fetch_add(1, std::memory_order_relaxed);
}

QJsonObject refNode(const QString& type, const QString& name) {
    QJsonObject o;
    o.insert(QStringLiteral("type"), type);
    o.insert(QStringLiteral("name"), name);
    if (type == NodeKind::Ident) {
        // Node identity for the validator's read-before-let bookkeeping: the
        // reference marks the exact parser node object in a WeakSet
        // (validator.js readsBeforeLet, 9cc041d0). QJsonObject is a value
        // type, so identity is carried by this private counter instead; it
        // is stripped from every dump and dropped by every clone.
        o.insert(QStringLiteral("_nid"), nextIdentNodeId());
    }
    return o;
}

int hexPairToInt(const QString& pair) {
    bool ok = false;
    const int v = pair.toInt(&ok, 16);
    return ok ? v : 0;
}

class Parser {
public:
    explicit Parser(QVector<Token> tokens, bool strictSubchainArguments = false,
                    bool keepPrivateKeys = false)
        : tokens_(std::move(tokens)), strictSubchainArguments_(strictSubchainArguments),
          keepPrivateKeys_(keepPrivateKeys) {}

    QJsonObject parseProgram();

private:
    QVector<Token> tokens_;
    int current_ = 0;
    bool strictSubchainArguments_ = false;
    // Keep the "_"-prefixed private keys (Ident position / node id, VarAssign
    // plan index) in the returned AST. nm::parse strips them (the reference's
    // dumps never see its non-enumerables); the validator pipeline parses
    // with them kept so validate() can read positions and statement order.
    bool keepPrivateKeys_ = false;

    // Track the search order for the program (set by the search
    // directive -- REQUIRED). hasSearch_ mirrors the reference's
    // `programSearchOrder !== null`.
    bool hasSearch_ = false;
    QStringList searchOrder_;
    QJsonArray namespaceImports_;
    QJsonObject namespaceDefault_;
    bool hasNamespaceDefault_ = false;
    QJsonObject migrationDirective_;
    QJsonObject seedDirective_;
    QJsonObject gamutDirective_;
    bool hasShaders_ = false;
    QJsonObject shadersDirective_;
    // A `let` at a part body's top level: a '.' on a later line starts the
    // part's chain tail instead of continuing the let's expression
    // (reference parser.js parsingPartLetExpression / isPartLetTailDot).
    bool parsingPartLetExpression_ = false;
    int partLetExpressionStart_ = -1;

    // --- cursor helpers ---------------------------------------------
    bool inBounds(int idx) const { return idx >= 0 && idx < tokens_.size(); }
    // Clamped read (defensive: the reference's `undefined` semantics for
    // an out-of-range peek() never trigger on a well-formed grammar walk,
    // but clamping to the trailing EOF token avoids any UB if one ever
    // did -- same defensive posture as the godot port's _peek()).
    const Token& peek() const { return tokens_.at(current_ < tokens_.size() ? current_ : tokens_.size() - 1); }
    Token advance() {
        const Token t = peek();
        current_++;
        return t;
    }
    QString typeAt(int idx) const { return inBounds(idx) ? tokens_.at(idx).type : QString(); }
    const Token* tokenAt(int idx) const { return inBounds(idx) ? &tokens_.at(idx) : nullptr; }

    static DslSyntaxError makeParserError(const QString& code, const QString& message,
                                         int line = -1, int col = -1,
                                         bool hasLine = false, bool hasCol = false,
                                         const QJsonObject& pos = QJsonObject(),
                                         const QString& severityOverride = QString()) {
        bool hasPosition = false;
        int pLine = 0, pCol = 0, pStart = -1, pEnd = -1;
        if (!pos.isEmpty()) {
            const QJsonValue lv = pos.value(QStringLiteral("line"));
            const QJsonValue cv = pos.value(QStringLiteral("column"));
            const QJsonValue sv = pos.value(QStringLiteral("start"));
            const QJsonValue ev = pos.value(QStringLiteral("end"));
            if (lv.isDouble() && cv.isDouble() && sv.isDouble() && ev.isDouble()) {
                pLine = lv.toInt();
                pCol = cv.toInt();
                pStart = sv.toInt();
                pEnd = ev.toInt();
                if (pLine > 0 && pCol > 0 && pStart >= 0 && pEnd >= pStart) {
                    hasPosition = true;
                }
            }
        }
        const bool hasLocation = (line > 0 && col > 0 && hasLine && hasCol);

        QJsonObject diagnostic;
        diagnostic.insert(QStringLiteral("code"), code);
        diagnostic.insert(QStringLiteral("stage"), diagStage(code));
        const QString severity = severityOverride.isEmpty() ? diagSeverity(code) : severityOverride;
        diagnostic.insert(QStringLiteral("severity"), severity);
        diagnostic.insert(QStringLiteral("message"), message);
        if (hasPosition) {
            QJsonObject loc;
            loc.insert(QStringLiteral("line"), pLine);
            loc.insert(QStringLiteral("column"), pCol);
            diagnostic.insert(QStringLiteral("location"), loc);

            QJsonObject span;
            span.insert(QStringLiteral("start"), pStart);
            span.insert(QStringLiteral("end"), pEnd);
            diagnostic.insert(QStringLiteral("span"), span);
        } else {
            if (hasLocation) {
                QJsonObject loc;
                loc.insert(QStringLiteral("line"), line);
                loc.insert(QStringLiteral("column"), col);
                diagnostic.insert(QStringLiteral("location"), loc);
            } else {
                diagnostic.insert(QStringLiteral("location"), QJsonValue(QJsonValue::Null));
            }
            diagnostic.insert(QStringLiteral("span"), QJsonValue(QJsonValue::Null));
        }

        const int errLine = hasPosition ? pLine : (hasLocation ? line : -1);
        const int errCol = hasPosition ? pCol : (hasLocation ? col : -1);
        return DslSyntaxError(message, errLine, errCol, diagnostic);
    }

    DslSyntaxError parserError(const QString& code, const QString& message, const Token& t,
                               const QString& severityOverride = QString()) const {
        QJsonObject pos;
        if (t.hasPosition) {
            pos.insert(QStringLiteral("line"), t.posLine);
            pos.insert(QStringLiteral("column"), t.posColumn);
            pos.insert(QStringLiteral("start"), t.posStart);
            pos.insert(QStringLiteral("end"), t.posEnd);
        }
        const bool hasLine = (t.line > 0 && (t.rawLine.isEmpty() || t.hasLine));
        const bool hasCol = (t.col > 0 && (t.rawCol.isEmpty() || t.hasCol));
        return makeParserError(code, message, t.line, t.col, hasLine, hasCol, pos, severityOverride);
    }

    DslSyntaxError parserErrorAt(const QString& code, const QString& core, const Token& t, const QString& suffix = QString()) const {
        const QString lineStr = t.rawLine.isEmpty() ? (t.line > 0 ? QString::number(t.line) : QStringLiteral("undefined")) : t.rawLine;
        const QString colStr = t.rawCol.isEmpty() ? (t.col > 0 ? QString::number(t.col) : QStringLiteral("undefined")) : t.rawCol;
        const QString message = QStringLiteral("%1 at line %2 col %3%4").arg(core, lineStr, colStr, suffix);
        return parserError(code, message, t);
    }

    Token expect(const QString& type, const QString& msg) {
        const Token t = peek();
        if (t.type == type) return advance();
        const QString code = (type == TokenType::RPAREN) ? QStringLiteral("P002") : QStringLiteral("P001");
        throw parserErrorAt(code, msg, t);
    }

    // Collect and consume any pending COMMENT tokens; returns their
    // lexemes as a JSON array of strings.
    QJsonArray collectComments() {
        QJsonArray comments;
        while (peek().type == TokenType::COMMENT) {
            comments.append(advance().lexeme);
        }
        return comments;
    }

    bool hasCallAfterDot(int index) const;

    QJsonObject parseRenderDirective();
    void parseSearchDirective();
    bool isDirectiveStart(const QString& name) const;
    void parseIntegerDirective(bool seed, bool hasOtherStatements);
    void parseGamutDirective(bool hasOtherStatements);
    void parseShadersDirective(bool hasOtherStatements);
    void validateNamespace(const Token& token);
    QJsonArray parseBlock();
    QJsonObject parseStatement(bool inPartBody = false);
    QJsonArray parseChain(const QString& context);
    QJsonObject parseChainElement(const QString& context);
    QJsonArray parseChainTail();
    bool isPartLetTailDot(int index) const;
    bool isPartDeclStart() const;
    QJsonObject parsePartDecl();
    QJsonArray parsePartBody();
    QJsonObject toUse(const QJsonObject& call);
    QJsonObject parseWriteCall();
    QJsonValue parseWriteId();
    void skipComments() { while (peek().type == TokenType::COMMENT) advance(); }
    QJsonObject parseSubchainCall();
    QJsonObject parseCall();
    QJsonObject parseArg() { return parseAdditive(); }
    void parseKwarg(QJsonObject& obj);
    QJsonObject parseAdditive();
    QJsonObject parseMultiplicative();
    QJsonObject parseUnary();
    QJsonObject parsePrimary();
    static double toNumber(const QJsonObject& node);

    QJsonObject transformOscInvocation(const QJsonObject& call, const Token& nameToken);
    QJsonObject transformMidiInvocation(const QJsonObject& call, const Token& nameToken,
                                        const QStringList& kwargOrder);
    QJsonObject transformAudioInvocation(const QJsonObject& call, const Token& nameToken,
                                         const QStringList& kwargOrder);
    QJsonObject transformFromInvocation(const QJsonObject& call, const Token& nameToken);
};

bool Parser::hasCallAfterDot(int index) const {
    int i = index + 1;
    if (typeAt(i) != TokenType::DOT) return false;
    while (typeAt(i) == TokenType::DOT) {
        if (isPartLetTailDot(i)) return false;
        const Token* seg = tokenAt(i + 1);
        if (!seg || !memberTokenTypes().contains(seg->type)) return false;
        i += 2;
    }
    return typeAt(i) == TokenType::LPAREN;
}

// Whether the DOT at `index` starts a part body's chain tail rather than
// continuing a part-level let's expression: the DOT is on a later line than
// the token before it, outside any bracket opened since the expression began
// (reference parser.js isPartLetTailDot).
bool Parser::isPartLetTailDot(int index) const {
    if (!parsingPartLetExpression_) return false;
    if (typeAt(index) != TokenType::DOT) return false;
    int depth = 0;
    for (int i = partLetExpressionStart_; i < index; ++i) {
        const QString t = typeAt(i);
        if (t == TokenType::LPAREN || t == TokenType::LBRACKET || t == TokenType::LBRACE) ++depth;
        else if (t == TokenType::RPAREN || t == TokenType::RBRACKET || t == TokenType::RBRACE) --depth;
    }
    if (depth != 0) return false;
    int previous = index - 1;
    while (typeAt(previous) == TokenType::COMMENT) --previous;
    const int line = inBounds(index) ? tokens_.at(index).line : 0;
    const int previousLine = inBounds(previous) ? tokens_.at(previous).line : line;
    return line > previousLine;
}

QJsonObject Parser::parseRenderDirective() {
    advance();
    expect(TokenType::LPAREN, QStringLiteral("Expect '('"));
    if (peek().type != TokenType::OUTPUT_REF) {
        // Reference throws with NO location suffix in error.message, but carries structured location.
        throw parserError(QStringLiteral("P005"), QStringLiteral("Expected output reference in render()"), peek());
    }
    QJsonObject out = refNode(NodeKind::OutputRef, advance().lexeme);
    expect(TokenType::RPAREN, QStringLiteral("Expect ')'"));
    return out;
}

QJsonObject Parser::parseProgram() {
    QJsonArray plans;
    QJsonArray vars;
    QJsonArray parts;
    QJsonObject render;
    bool hasRender = false;
    QJsonArray trailingComments;

    while (peek().type != TokenType::EOF_) {
        if (peek().type == TokenType::SEMICOLON) {
            advance();
            continue;
        }
        const QJsonArray leadingComments = collectComments();
        if (peek().type == TokenType::EOF_) {
            for (const QJsonValue& c : leadingComments) trailingComments.append(c);
            break;
        }
        // A semicolon right after a comment routes back to the top of the
        // loop (which then advances it) rather than falling into the
        // SEARCH/RENDER/statement checks below -- matches the reference's
        // otherwise-identical `if (peek().type === 'SEMICOLON') { continue }`.
        if (peek().type == TokenType::SEMICOLON) {
            continue;
        }
        if (peek().type == TokenType::SEARCH) {
            if (!plans.isEmpty() || !vars.isEmpty() || !parts.isEmpty() || hasRender) {
                const Token t = peek();
                throw parserErrorAt(QStringLiteral("P004"),
                                    QStringLiteral("'search' directive must appear before other statements"), t);
            }
            parseSearchDirective();
            continue;
        }
        const bool seed = isDirectiveStart(QStringLiteral("seed"));
        if (seed || isDirectiveStart(QStringLiteral("migration"))) {
            parseIntegerDirective(seed, !plans.isEmpty() || !vars.isEmpty() || !parts.isEmpty() || hasRender);
            continue;
        }
        if (isDirectiveStart(QStringLiteral("gamut"))) {
            parseGamutDirective(!plans.isEmpty() || !vars.isEmpty() || !parts.isEmpty() || hasRender);
            continue;
        }
        if (isDirectiveStart(QStringLiteral("shaders"))) {
            parseShadersDirective(!plans.isEmpty() || !vars.isEmpty() || !parts.isEmpty() || hasRender);
            continue;
        }
        // `part <name> {` declares a part. `part` is not a keyword.
        if (isPartDeclStart()) {
            QJsonObject decl = parsePartDecl();
            if (!leadingComments.isEmpty()) {
                decl.insert(QStringLiteral("leadingComments"), leadingComments);
            }
            // Statement order, as for a let (reference planIndex).
            decl.insert(QStringLiteral("_planIndex"), plans.size());
            parts.append(decl);
            while (peek().type == TokenType::SEMICOLON) advance();
            continue;
        }
        if (peek().type == TokenType::RENDER) {
            // consumeRender() inlined: the reference's "Duplicate render()"
            // guard is unreachable given the unconditional `break` right
            // after (see file header note) -- ported for structural
            // fidelity anyway.
            if (hasRender) {
                const Token t = peek();
                throw parserErrorAt(QStringLiteral("P005"), QStringLiteral("Duplicate render() directive"), t);
            }
            render = parseRenderDirective();
            hasRender = true;
            while (peek().type == TokenType::SEMICOLON) advance();
            if (!leadingComments.isEmpty()) {
                render.insert(QStringLiteral("leadingComments"), leadingComments);
            }
            const QJsonArray trailing = collectComments();
            for (const QJsonValue& c : trailing) trailingComments.append(c);
            break;
        }
        QJsonObject stmt = parseStatement();
        if (!leadingComments.isEmpty()) {
            stmt.insert(QStringLiteral("leadingComments"), leadingComments);
        }
        if (stmt.value(QStringLiteral("type")).toString() == NodeKind::VarAssign) {
            // Reference 9cc041d0: the number of plans written before this
            // let. Non-enumerable in the reference (AST shape unchanged);
            // private key here, stripped by nm::parse and read by the
            // validator's statement-order let declaration.
            stmt.insert(QStringLiteral("_planIndex"), plans.size());
            vars.append(stmt);
        } else {
            plans.append(stmt);
        }
        while (peek().type == TokenType::SEMICOLON) advance();
    }
    const Token eof = expect(TokenType::EOF_, QStringLiteral("Expected end of input"));
    if (!hasSearch_ || searchOrder_.isEmpty()) {
        throw parserError(QStringLiteral("P004"), QStringLiteral(
            "Missing required 'search' directive. Every program must start with 'search <namespace>, ...' "
            "to specify namespace search order."), eof);
    }

    QJsonObject program;
    program.insert(QStringLiteral("type"), NodeKind::Program);
    program.insert(QStringLiteral("plans"), plans);
    program.insert(QStringLiteral("render"), hasRender ? QJsonValue(render) : QJsonValue(QJsonValue::Null));
    if (!parts.isEmpty()) program.insert(QStringLiteral("parts"), parts);
    if (!vars.isEmpty()) program.insert(QStringLiteral("vars"), vars);
    if (!seedDirective_.isEmpty()) program.insert(QStringLiteral("seed"), seedDirective_);
    if (!gamutDirective_.isEmpty()) program.insert(QStringLiteral("gamut"), gamutDirective_);
    if (!migrationDirective_.isEmpty()) program.insert(QStringLiteral("migration"), migrationDirective_);
    if (hasShaders_) program.insert(QStringLiteral("shaders"), shadersDirective_);
    if (!trailingComments.isEmpty()) program.insert(QStringLiteral("trailingComments"), trailingComments);

    QJsonArray searchOrderJson;
    for (const QString& ns : searchOrder_) searchOrderJson.append(ns);
    QJsonObject namespaceMeta;
    namespaceMeta.insert(QStringLiteral("imports"), namespaceImports_);
    namespaceMeta.insert(QStringLiteral("default"),
                          hasNamespaceDefault_ ? QJsonValue(namespaceDefault_) : QJsonValue(QJsonValue::Null));
    namespaceMeta.insert(QStringLiteral("searchOrder"), searchOrderJson);
    program.insert(QStringLiteral("namespace"), namespaceMeta);
    return keepPrivateKeys_ ? program : stripPrivatePos(program).toObject();
}

// `part <name> {` declares a part. `part` is not a keyword (reference
// parser.js isPartDeclStart).
bool Parser::isPartDeclStart() const {
    const Token& t = peek();
    const Token* name = tokenAt(current_ + 1);
    const Token* brace = tokenAt(current_ + 2);
    return t.type == TokenType::IDENT && t.lexeme == QStringLiteral("part")
        && name && name->type == TokenType::IDENT
        && brace && brace->type == TokenType::LBRACE;
}

QJsonObject Parser::parsePartDecl() {
    const Token t = advance(); // consume 'part'
    const QString name = advance().lexeme;
    const QJsonArray body = parsePartBody();
    QJsonObject node;
    node.insert(QStringLiteral("type"), NodeKind::PartDecl);
    node.insert(QStringLiteral("name"), name);
    node.insert(QStringLiteral("body"), body);
    node.insert(QStringLiteral("loc"), ast::loc(t.line, t.col));
    return node;
}

// A part body holds chain tails ('.' elements) and statements. A part has no
// maybe tails in this port (maybe is not parsed), so only '.' starts one.
QJsonArray Parser::parsePartBody() {
    expect(TokenType::LBRACE, QStringLiteral("Expect '{'"));
    QJsonArray body;
    while (true) {
        const QJsonArray leadingComments = collectComments();
        if (peek().type == TokenType::RBRACE) break;
        QJsonObject stmt;
        if (peek().type == TokenType::DOT) {
            QJsonObject tail;
            tail.insert(QStringLiteral("type"), NodeKind::ChainTail);
            tail.insert(QStringLiteral("chain"), parseChainTail());
            stmt = tail;
        } else {
            stmt = parseStatement(true);
        }
        if (!leadingComments.isEmpty()) stmt.insert(QStringLiteral("leadingComments"), leadingComments);
        body.append(stmt);
        while (peek().type == TokenType::SEMICOLON) advance();
    }
    expect(TokenType::RBRACE, QStringLiteral("Expect '}'"));
    return body;
}

// A chain fragment that continues another chain: '.' elements, up to a token
// that cannot continue it (reference parseChainTail, without maybe tails).
QJsonArray Parser::parseChainTail() {
    QJsonArray calls;
    while (true) {
        const int savedPos = current_;
        const QJsonArray leadingComments = collectComments();
        if (peek().type != TokenType::DOT) {
            current_ = savedPos;
            break;
        }
        advance(); // consume '.'
        const QJsonArray postDotComments = collectComments();
        QJsonArray allComments;
        for (const QJsonValue& c : leadingComments) allComments.append(c);
        for (const QJsonValue& c : postDotComments) allComments.append(c);
        QJsonObject element = parseChainElement(QStringLiteral("statement"));
        if (!allComments.isEmpty()) element.insert(QStringLiteral("leadingComments"), allComments);
        calls.append(element);
    }
    return calls;
}

// One chain element after a '.', in statement or expression context
// (reference parseChainElement). Kept in one place so a chain head, a chain
// body and a part's chain tail become the same node types, `use()` included.
QJsonObject Parser::parseChainElement(const QString& context) {
    const QString nextType = peek().type;
    if (nextType == TokenType::WRITE || nextType == TokenType::WRITE3D) {
        if (context == QStringLiteral("expression")) {
            const Token t = peek();
            throw parserErrorAt(QStringLiteral("P005"),
                                QStringLiteral("'.write()' is only allowed in statement context"), t);
        }
        return parseWriteCall();
    }
    if (nextType == TokenType::SUBCHAIN) return parseSubchainCall();
    const QJsonObject call = parseCall();
    if (call.value(QStringLiteral("type")).toString() == NodeKind::Call
        && call.value(QStringLiteral("name")).toString() == QStringLiteral("use")) {
        return toUse(call);
    }
    return call;
}

// `use(partName, _id: ...)`: the chain node that expands a part where it is
// written (reference toUse). The part is the one positional argument; every
// other argument is by name.
QJsonObject Parser::toUse(const QJsonObject& call) {
    const QJsonArray args = call.value(QStringLiteral("args")).toArray();
    if (args.size() != 1) {
        const QJsonObject loc = call.value(QStringLiteral("loc")).toObject();
        Token t;
        t.line = loc.value(QStringLiteral("line")).toInt();
        t.col = loc.value(QStringLiteral("col")).toInt();
        t.hasLine = t.line > 0;
        t.hasCol = t.col > 0;
        throw parserErrorAt(QStringLiteral("P007"),
                            QStringLiteral("use() takes one part, and its other arguments by name"), t);
    }
    QJsonObject node;
    node.insert(QStringLiteral("type"), NodeKind::Use);
    node.insert(QStringLiteral("target"), args.at(0));
    node.insert(QStringLiteral("loc"), call.value(QStringLiteral("loc")));
    if (call.value(QStringLiteral("kwargs")).isObject()) {
        node.insert(QStringLiteral("kwargs"), call.value(QStringLiteral("kwargs")));
    }
    return node;
}

void Parser::parseSearchDirective() {
    if (hasSearch_) {
        const Token t = peek();
        throw parserErrorAt(QStringLiteral("P004"),
                            QStringLiteral("Only one search directive is allowed per program"), t);
    }
    advance(); // consume 'search'
    QStringList namespaces;

    const Token first = peek();
    if (!namespaceTokenTypes().contains(first.type)) {
        throw parserErrorAt(QStringLiteral("P004"),
                            QStringLiteral("Expected namespace identifier after search"), first);
    }
    advance();
    validateNamespace(first);
    namespaces.append(first.lexeme);

    while (peek().type == TokenType::COMMA) {
        advance();
        const Token nsToken = peek();
        if (!namespaceTokenTypes().contains(nsToken.type)) {
            throw parserErrorAt(QStringLiteral("P004"),
                                QStringLiteral("Expected namespace identifier after comma"), nsToken);
        }
        advance();
        validateNamespace(nsToken);
        namespaces.append(nsToken.lexeme);
    }

    hasSearch_ = true;
    searchOrder_ = namespaces;

    namespaceImports_ = QJsonArray();
    for (const QString& nm : namespaces) {
        QJsonObject imp;
        imp.insert(QStringLiteral("name"), nm);
        imp.insert(QStringLiteral("source"), QStringLiteral("search"));
        imp.insert(QStringLiteral("explicit"), true);
        namespaceImports_.append(imp);
    }
    namespaceDefault_ = QJsonObject();
    namespaceDefault_.insert(QStringLiteral("name"), namespaces.first());
    namespaceDefault_.insert(QStringLiteral("source"), QStringLiteral("search"));
    namespaceDefault_.insert(QStringLiteral("explicit"), true);
    hasNamespaceDefault_ = true;

    while (peek().type == TokenType::SEMICOLON) advance();
}

bool Parser::isDirectiveStart(const QString& name) const {
    const Token& t = peek();
    if (t.type != TokenType::IDENT || t.lexeme != name) return false;
    const QString next = typeAt(current_ + 1);
    return next != TokenType::LPAREN && next != TokenType::DOT;
}

void Parser::parseIntegerDirective(bool seed, bool hasOtherStatements) {
    const Token directive = advance();
    const QString code = seed ? QStringLiteral("P011") : QStringLiteral("P013");
    const QString name = seed ? QStringLiteral("seed") : QStringLiteral("migration");
    auto& field = seed ? seedDirective_ : migrationDirective_;
    if (!field.isEmpty()) {
        throw parserErrorAt(code, QStringLiteral("Only one %1 directive is allowed per program").arg(name), directive);
    }
    if (hasOtherStatements) {
        throw parserErrorAt(code, QStringLiteral("'%1' directive must appear before other statements").arg(name), directive);
    }
    if (!hasSearch_) {
        throw parserErrorAt(code, QStringLiteral("'%1' directive must follow the search directive").arg(name), directive);
    }
    const Token token = peek();
    static const QRegularExpression digits(QStringLiteral("^[0-9]+$"));
    bool ok = false;
    const quint32 value = token.lexeme.toUInt(&ok);
    if (token.type != TokenType::NUMBER || !digits.match(token.lexeme).hasMatch() || !ok || (!seed && !value)) {
        throw parserErrorAt(code, seed ? QStringLiteral("The seed must be a whole number from 0 to 4294967295")
                                       : QStringLiteral("The migration revision must be a whole number from 1 to 4294967295"), token);
    }
    advance();
    field.insert(QStringLiteral("value"), static_cast<double>(value));
    field.insert(QStringLiteral("loc"), ast::loc(directive.line, directive.col));
    while (peek().type == TokenType::SEMICOLON) advance();
}

void Parser::parseGamutDirective(bool hasOtherStatements) {
    const Token directive = advance();
    const QString code = QStringLiteral("P012");
    if (!gamutDirective_.isEmpty()) {
        throw parserErrorAt(code, QStringLiteral("Only one gamut directive is allowed per program"), directive);
    }
    if (hasOtherStatements) {
        throw parserErrorAt(code, QStringLiteral("'gamut' directive must appear before other statements"), directive);
    }
    if (!hasSearch_) {
        throw parserErrorAt(code, QStringLiteral("'gamut' directive must follow the search directive"), directive);
    }
    const Token token = peek();
    if (token.type != TokenType::IDENT || token.lexeme != QStringLiteral("p3")) {
        throw parserErrorAt(code, QStringLiteral("The gamut must be p3"), token);
    }
    advance();
    gamutDirective_.insert(QStringLiteral("value"), token.lexeme);
    gamutDirective_.insert(QStringLiteral("loc"), ast::loc(directive.line, directive.col));
    while (peek().type == TokenType::SEMICOLON) advance();
}

void Parser::parseShadersDirective(bool hasOtherStatements) {
    static const QRegularExpression shadersVersionRe(QStringLiteral("^1(?:\\.(?:0|[1-9][0-9]*)){0,2}$"));
    const Token t = advance(); // consume 'shaders'
    if (hasShaders_) {
        throw parserErrorAt(QStringLiteral("P014"),
                            QStringLiteral("Only one shaders directive is allowed per program"), t);
    }
    if (hasOtherStatements) {
        throw parserErrorAt(QStringLiteral("P014"),
                            QStringLiteral("'shaders' directive must appear before other statements"), t);
    }
    if (!hasSearch_) {
        throw parserErrorAt(QStringLiteral("P014"),
                            QStringLiteral("'shaders' directive must follow the search directive"), t);
    }
    const Token first = peek();
    if (first.type != TokenType::NUMBER || first.line != t.line) {
        throw parserErrorAt(QStringLiteral("P014"),
                            QStringLiteral("The shaders version must be a 1.x version (1, 1.0, or 1.0.353)"), first);
    }
    Token prev = advance();
    QString version = prev.lexeme;
    while (peek().type == TokenType::NUMBER
           && peek().lexeme.startsWith(QLatin1Char('.'))
           && peek().line == prev.line
           && peek().col == prev.col + prev.lexeme.size()) {
        prev = advance();
        version += prev.lexeme;
    }
    const Token trailing = peek();
    if (trailing.line == t.line
        && trailing.type != TokenType::EOF_
        && trailing.type != TokenType::SEMICOLON
        && trailing.type != TokenType::COMMENT) {
        throw parserErrorAt(QStringLiteral("P014"),
                            QStringLiteral("Unexpected token '%1' in shaders directive").arg(trailing.lexeme),
                            trailing);
    }
    if (!shadersVersionRe.match(version).hasMatch()) {
        throw parserErrorAt(QStringLiteral("P014"),
                            QStringLiteral("The shaders version '%1' must be a 1.x version (1, 1.0, or 1.0.353)").arg(version),
                            first);
    }
    QJsonObject loc;
    loc.insert(QStringLiteral("line"), t.line);
    loc.insert(QStringLiteral("col"), t.col);
    QJsonObject directive;
    directive.insert(QStringLiteral("value"), version);
    directive.insert(QStringLiteral("loc"), loc);
    shadersDirective_ = directive;
    hasShaders_ = true;
    while (peek().type == TokenType::SEMICOLON) advance();
}

void Parser::validateNamespace(const Token& token) {
    if (!isValidNamespaceName(token.lexeme)) {
        throw parserErrorAt(QStringLiteral("P004"),
                            QStringLiteral("Invalid namespace '%1'").arg(token.lexeme),
                            token,
                            QStringLiteral(". Valid namespaces: %1").arg(validNamespaces().join(QStringLiteral(", "))));
    }
}

QJsonArray Parser::parseBlock() {
    expect(TokenType::LBRACE, QStringLiteral("Expect '{'"));
    QJsonArray body;
    // Reference 660e2680 (GAP-010): comments attach to the next statement in
    // the block, as at top level. Comments before the closing '}' stay on the
    // block as a non-enumerable trailingComments list in the reference;
    // that property is unparser-only and invisible to every dump this port
    // produces, so it is not represented here.
    while (true) {
        const QJsonArray leadingComments = collectComments();
        if (peek().type == TokenType::RBRACE) {
            break;
        }
        QJsonObject stmt = parseStatement();
        if (!leadingComments.isEmpty()) {
            stmt.insert(QStringLiteral("leadingComments"), leadingComments);
        }
        body.append(stmt);
        while (peek().type == TokenType::SEMICOLON) advance();
    }
    expect(TokenType::RBRACE, QStringLiteral("Expect '}'"));
    return body;
}

QJsonObject Parser::parseStatement(bool inPartBody) {
    if (peek().type == TokenType::SEARCH) {
        const Token t = peek();
        throw parserErrorAt(QStringLiteral("P004"),
                            QStringLiteral("'search' directive is only allowed at the start of the program"), t);
    }
    if (peek().type == TokenType::LET) {
        advance();
        const QString name = expect(TokenType::IDENT, QStringLiteral("Expected identifier")).lexeme;
        expect(TokenType::EQUAL, QStringLiteral("Expect '='"));
        if (!exprStartTokens().contains(peek().type)) {
            const Token t = peek();
            throw parserErrorAt(QStringLiteral("P001"), QStringLiteral("Expected expression after '='"), t);
        }
        const bool previousPartLetExpression = parsingPartLetExpression_;
        const int previousPartLetExpressionStart = partLetExpressionStart_;
        parsingPartLetExpression_ = inPartBody;
        partLetExpressionStart_ = inPartBody ? current_ : -1;
        QJsonObject expr;
        try {
            expr = parseAdditive();
        } catch (...) {
            parsingPartLetExpression_ = previousPartLetExpression;
            partLetExpressionStart_ = previousPartLetExpressionStart;
            throw;
        }
        parsingPartLetExpression_ = previousPartLetExpression;
        partLetExpressionStart_ = previousPartLetExpressionStart;
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::VarAssign);
        node.insert(QStringLiteral("name"), name);
        node.insert(QStringLiteral("expr"), expr);
        return node;
    }

    const QString tt = peek().type;
    if (tt == TokenType::IF) {
        advance();
        expect(TokenType::LPAREN, QStringLiteral("Expect '('"));
        const QJsonObject condition = parseAdditive();
        expect(TokenType::RPAREN, QStringLiteral("Expect ')'"));
        const QJsonArray thenBlock = parseBlock();
        QJsonArray elifList;
        while (peek().type == TokenType::ELIF) {
            advance();
            expect(TokenType::LPAREN, QStringLiteral("Expect '('"));
            const QJsonObject ec = parseAdditive();
            expect(TokenType::RPAREN, QStringLiteral("Expect ')'"));
            const QJsonArray body = parseBlock();
            QJsonObject elifEntry;
            elifEntry.insert(QStringLiteral("condition"), ec);
            elifEntry.insert(QStringLiteral("then"), body);
            elifList.append(elifEntry);
        }
        QJsonValue elseBranch = QJsonValue(QJsonValue::Null);
        if (peek().type == TokenType::ELSE) {
            advance();
            elseBranch = parseBlock();
        }
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::IfStmt);
        node.insert(QStringLiteral("condition"), condition);
        node.insert(QStringLiteral("then"), thenBlock);
        node.insert(QStringLiteral("elif"), elifList);
        node.insert(QStringLiteral("else"), elseBranch);
        return node;
    }
    if (tt == TokenType::BREAK) {
        advance();
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Break);
        return node;
    }
    if (tt == TokenType::CONTINUE) {
        advance();
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Continue);
        return node;
    }
    if (tt == TokenType::RETURN) {
        advance();
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Return);
        if (exprStartTokens().contains(peek().type)) {
            node.insert(QStringLiteral("value"), parseAdditive());
        }
        return node;
    }

    const QJsonArray chain = parseChain(QStringLiteral("statement"));
    // Extract write/write3d only if the chain TERMINATES with a
    // Write/Write3D node -- mid-chain writes don't count as terminal.
    QJsonValue write = QJsonValue(QJsonValue::Null);
    QJsonValue write3d = QJsonValue(QJsonValue::Null);
    if (!chain.isEmpty()) {
        const QJsonObject lastNode = chain.last().toObject();
        const QString lastType = lastNode.value(QStringLiteral("type")).toString();
        if (lastType == NodeKind::Write) {
            write = lastNode.value(QStringLiteral("surface"));
        } else if (lastType == NodeKind::Write3D) {
            QJsonObject w3;
            w3.insert(QStringLiteral("tex3d"), lastNode.value(QStringLiteral("tex3d")));
            w3.insert(QStringLiteral("geo"), lastNode.value(QStringLiteral("geo")));
            write3d = w3;
        }
    }
    // NOTE: this wrapper deliberately has NO "type" key (identified by
    // the "chain" key alone) -- matches the reference exactly.
    QJsonObject stmt;
    stmt.insert(QStringLiteral("chain"), chain);
    stmt.insert(QStringLiteral("write"), write);
    stmt.insert(QStringLiteral("write3d"), write3d);
    return stmt;
}

QJsonArray Parser::parseChain(const QString& context) {
    QJsonObject head = parseCall();
    if (head.value(QStringLiteral("type")).toString() == NodeKind::Call
        && head.value(QStringLiteral("name")).toString() == QStringLiteral("use")) {
        head = toUse(head);
    }
    QJsonArray calls;
    calls.append(head);
    while (true) {
        // Comments can appear before the DOT in a chain (e.g. `noise() \n
        // // comment \n .bloom()`); if there is no DOT after them, restore
        // position so they belong to whatever follows this chain instead.
        const int savedPos = current_;
        const QJsonArray leadingComments = collectComments();
        if (peek().type != TokenType::DOT) {
            current_ = savedPos;
            break;
        }
        // A part-level let ends at a '.' on a later line: the DOT begins the
        // part's chain tail (reference parseChain's isPartLetTailDot guard).
        if (context == QStringLiteral("expression") && isPartLetTailDot(current_)) {
            current_ = savedPos;
            break;
        }
        advance(); // consume '.'
        const QJsonArray postDotComments = collectComments();
        QJsonArray allComments;
        for (const QJsonValue& c : leadingComments) allComments.append(c);
        for (const QJsonValue& c : postDotComments) allComments.append(c);
        QJsonObject call = parseChainElement(context);
        if (!allComments.isEmpty()) call.insert(QStringLiteral("leadingComments"), allComments);
        calls.append(call);
    }
    return calls;
}

QJsonObject Parser::parseWriteCall() {
    const Token tok = peek();
    const QString tokenType = tok.type;
    const int tokenLine = tok.line;
    const int tokenCol = tok.col;

    if (tokenType == TokenType::WRITE) {
        advance(); // consume 'write'
        expect(TokenType::LPAREN, QStringLiteral("Expect '('"));
        QJsonObject surface;
        const QString pt = peek().type;
        if (pt == TokenType::OUTPUT_REF) {
            surface = refNode(NodeKind::OutputRef, advance().lexeme);
        } else if (pt == TokenType::XYZ_REF) {
            surface = refNode(NodeKind::XyzRef, advance().lexeme);
        } else if (pt == TokenType::VEL_REF) {
            surface = refNode(NodeKind::VelRef, advance().lexeme);
        } else if (pt == TokenType::RGBA_REF) {
            surface = refNode(NodeKind::RgbaRef, advance().lexeme);
        } else if (pt == TokenType::MESH_REF) {
            surface = refNode(NodeKind::MeshRef, advance().lexeme);
        } else if (pt == TokenType::IDENT && peek().lexeme == QStringLiteral("none")) {
            // "none" is a valid target meaning "don't write to any surface".
            surface = refNode(NodeKind::OutputRef, advance().lexeme);
        } else {
            const Token p = peek();
            throw parserErrorAt(
                QStringLiteral("P005"),
                QStringLiteral(
                    "write() requires an explicit surface reference (e.g., o0, o1, xyz0, vel0, rgba0, mesh0, none)"),
                p);
        }
        const QJsonValue id = parseWriteId();
        expect(TokenType::RPAREN, QStringLiteral("Expect ')'"));
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Write);
        node.insert(QStringLiteral("surface"), surface);
        node.insert(QStringLiteral("loc"), ast::loc(tokenLine, tokenCol));
        if (!id.isUndefined()) node.insert(QStringLiteral("_id"), id);
        return node;
    }
    if (tokenType == TokenType::WRITE3D) {
        advance(); // consume 'write3d'
        expect(TokenType::LPAREN, QStringLiteral("Expect '('"));
        QJsonObject tex3d;
        QString pt = peek().type;
        if (pt == TokenType::IDENT || pt == TokenType::OUTPUT_REF || pt == TokenType::VOL_REF) {
            if (pt == TokenType::OUTPUT_REF) {
                tex3d = refNode(NodeKind::OutputRef, advance().lexeme);
            } else if (pt == TokenType::VOL_REF) {
                tex3d = refNode(NodeKind::VolRef, advance().lexeme);
            } else {
                tex3d = refNode(NodeKind::Ident, advance().lexeme);
            }
        } else {
            const Token p = peek();
            throw parserErrorAt(QStringLiteral("P005"), QStringLiteral("Expected tex3d reference in write3d()"), p);
        }
        expect(TokenType::COMMA, QStringLiteral("Expect ',' between tex3d and geo in write3d()"));
        QJsonObject geo;
        pt = peek().type;
        if (pt == TokenType::IDENT || pt == TokenType::OUTPUT_REF || pt == TokenType::GEO_REF) {
            if (pt == TokenType::OUTPUT_REF) {
                geo = refNode(NodeKind::OutputRef, advance().lexeme);
            } else if (pt == TokenType::GEO_REF) {
                geo = refNode(NodeKind::GeoRef, advance().lexeme);
            } else {
                geo = refNode(NodeKind::Ident, advance().lexeme);
            }
        } else {
            const Token p = peek();
            throw parserErrorAt(QStringLiteral("P005"), QStringLiteral("Expected geo reference in write3d()"), p);
        }
        const QJsonValue id = parseWriteId();
        expect(TokenType::RPAREN, QStringLiteral("Expect ')'"));
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Write3D);
        node.insert(QStringLiteral("tex3d"), tex3d);
        node.insert(QStringLiteral("geo"), geo);
        node.insert(QStringLiteral("loc"), ast::loc(tokenLine, tokenCol));
        if (!id.isUndefined()) node.insert(QStringLiteral("_id"), id);
        return node;
    }
    Token dummy;
    dummy.line = tokenLine;
    dummy.col = tokenCol;
    dummy.hasLine = (tokenLine > 0);
    dummy.hasCol = (tokenCol > 0);
    throw parserError(QStringLiteral("P005"),
                      QStringLiteral("Expected write or write3d at line %1 col %2").arg(tokenLine).arg(tokenCol),
                      dummy);
}

QJsonValue Parser::parseWriteId() {
    const Token* key = tokenAt(current_ + 1);
    if (peek().type != TokenType::COMMA || !key || key->type != TokenType::IDENT
        || key->lexeme != QStringLiteral("_id") || typeAt(current_ + 2) != TokenType::COLON) {
        return QJsonValue(QJsonValue::Undefined);
    }
    advance();
    QJsonObject kwargs;
    parseKwarg(kwargs);
    return kwargs.value(QStringLiteral("_id"));
}

QJsonObject Parser::parseSubchainCall() {
    const Token nameToken = peek();

    advance(); // consume 'subchain'
    expect(TokenType::LPAREN, QStringLiteral("Expect '(' after subchain"));

    // Machine-readable subchain-argument reports. Order follows the
    // offending token in the source. Default mode collects them onto the
    // Subchain node as non-enumerable metadata (surfaced by validate());
    // strict mode throws with the same codes.
    QJsonArray argDiagnostics;
    auto reportArgIssue = [&](const QString& code, const QString& message, const Token& token) {
        if (strictSubchainArguments_) {
            throw parserError(code, message, token, QStringLiteral("error"));
        }
        QJsonObject report;
        report.insert(QStringLiteral("code"), code);
        report.insert(QStringLiteral("message"), message);
        report.insert(QStringLiteral("severity"), diagSeverity(code));
        if (token.hasPosition) {
            QJsonObject loc;
            loc.insert(QStringLiteral("line"), token.posLine);
            loc.insert(QStringLiteral("column"), token.posColumn);
            report.insert(QStringLiteral("location"), loc);

            QJsonObject span;
            span.insert(QStringLiteral("start"), token.posStart);
            span.insert(QStringLiteral("end"), token.posEnd);
            report.insert(QStringLiteral("span"), span);
        } else if (token.line > 0 && token.col > 0 && (token.rawLine.isEmpty() || token.hasLine) && (token.rawCol.isEmpty() || token.hasCol)) {
            QJsonObject loc;
            loc.insert(QStringLiteral("line"), token.line);
            loc.insert(QStringLiteral("column"), token.col);
            report.insert(QStringLiteral("location"), loc);
        }
        argDiagnostics.append(report);
    };

    static const QStringList subchainKeys = { QStringLiteral("name"), QStringLiteral("id") };

    // key -> {type:'String', value:...}; ANY identifier key is syntactically
    // accepted here (matches the reference), but only "name"/"id" are ever
    // read back below -- everything else is silently discarded.
    QJsonObject kwargs;
    if (peek().type != TokenType::RPAREN) {
        if (peek().type == TokenType::STRING) {
            // Positional name: subchain("name"). NOTE this is an if/else-if
            // with the keyword-loop branch below -- a positional string
            // can NEVER be followed by more args (e.g. `subchain("n", id:
            // "x")` is a syntax error, not "name + id"): only one of the
            // two branches ever runs.
            QJsonObject nameVal;
            nameVal.insert(QStringLiteral("type"), NodeKind::String);
            nameVal.insert(QStringLiteral("value"), advance().lexeme);
            kwargs.insert(QStringLiteral("name"), nameVal);
        } else if (peek().type == TokenType::IDENT && typeAt(current_ + 1) == TokenType::COLON) {
            // Keyword arguments: subchain(name: "...", id: "...")
            while (peek().type == TokenType::IDENT && typeAt(current_ + 1) == TokenType::COLON) {
                const Token keyToken = advance();
                const QString key = keyToken.lexeme;
                advance(); // consume ':'
                if (peek().type != TokenType::STRING) {
                    throw parserErrorAt(QStringLiteral("P006"), QStringLiteral("Expected string value for subchain %1").arg(key),
                                        peek());
                }
                const QString value = advance().lexeme;
                if (!subchainKeys.contains(key)) {
                    reportArgIssue(
                        QStringLiteral("P008"),
                        QStringLiteral("Unknown subchain argument '%1' at line %2 col %3. Valid keys: name, id. The value is discarded.")
                            .arg(key).arg(keyToken.line).arg(keyToken.col),
                        keyToken);
                } else if (kwargs.contains(key)) {
                    reportArgIssue(
                        QStringLiteral("P009"),
                        QStringLiteral("Duplicate subchain argument '%1' at line %2 col %3. The last value wins.")
                            .arg(key).arg(keyToken.line).arg(keyToken.col),
                        keyToken);
                }
                QJsonObject val;
                val.insert(QStringLiteral("type"), NodeKind::String);
                val.insert(QStringLiteral("value"), value);
                kwargs.insert(key, val);
                if (peek().type == TokenType::COMMA) {
                    advance(); // consume ','
                } else if (peek().type == TokenType::IDENT && typeAt(current_ + 1) == TokenType::COLON) {
                    reportArgIssue(
                        QStringLiteral("P010"),
                        QStringLiteral("Missing ',' between subchain arguments at line %1 col %2")
                            .arg(peek().line).arg(peek().col),
                        peek());
                }
            }
        }
    }
    expect(TokenType::RPAREN, QStringLiteral("Expect ')' after subchain arguments"));
    expect(TokenType::LBRACE, QStringLiteral("Expect '{' to start subchain body"));

    QJsonArray body;
    while (peek().type != TokenType::RBRACE) {
        const QJsonArray leadingComments = collectComments();
        if (peek().type == TokenType::RBRACE) break;
        if (peek().type != TokenType::DOT) {
            throw parserErrorAt(QStringLiteral("P006"), QStringLiteral("Expected '.' before chain element in subchain body"),
                                peek());
        }
        advance(); // consume '.'
        const QJsonArray postDotComments = collectComments();
        QJsonArray allComments;
        for (const QJsonValue& c : leadingComments) allComments.append(c);
        for (const QJsonValue& c : postDotComments) allComments.append(c);
        QJsonObject call = parseCall();
        if (!allComments.isEmpty()) call.insert(QStringLiteral("leadingComments"), allComments);
        body.append(call);
    }
    expect(TokenType::RBRACE, QStringLiteral("Expect '}' to end subchain body"));

    if (body.isEmpty()) {
        throw parserErrorAt(QStringLiteral("P006"), QStringLiteral("Subchain body cannot be empty"), nameToken);
    }

    // Reference: `kwargs.name?.value || null` -- a FALSY-OR, so an
    // explicitly empty-string value ALSO becomes null, not "". Ported
    // verbatim (see file header note); do not "fix" this.
    auto resolveFalsyStringOrNull = [&](const QString& key) -> QJsonValue {
        if (!kwargs.contains(key)) return QJsonValue(QJsonValue::Null);
        const QString value = kwargs.value(key).toObject().value(QStringLiteral("value")).toString();
        return value.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(value);
    };

    QJsonObject node;
    node.insert(QStringLiteral("type"), NodeKind::Subchain);
    node.insert(QStringLiteral("name"), resolveFalsyStringOrNull(QStringLiteral("name")));
    node.insert(QStringLiteral("id"), resolveFalsyStringOrNull(QStringLiteral("id")));
    node.insert(QStringLiteral("body"), body);
    node.insert(QStringLiteral("loc"), ast::loc(nameToken.line, nameToken.col));
    if (!argDiagnostics.isEmpty()) {
        node.insert(QStringLiteral("subchainArgumentDiagnostics"), argDiagnostics);
    }
    return node;
}

QJsonObject Parser::parseCall() {
    const Token nameToken = expect(TokenType::IDENT, QStringLiteral("Expected identifier"));
    // Inline namespace syntax (e.g., nd.noise()) is forbidden. This ONLY
    // fires for exactly one dot segment immediately followed by a call;
    // two-or-more-segment dotted calls fall through to the unconditional
    // expect(LPAREN) below and hit the generic "Expect '('" instead (a
    // reference bug-for-bug -- see file header note).
    if (peek().type == TokenType::DOT) {
        const Token* next = tokenAt(current_ + 1);
        if (next && next->type == TokenType::IDENT) {
            const Token* after = tokenAt(current_ + 2);
            if (after && after->type == TokenType::LPAREN) {
                throw parserErrorAt(
                    QStringLiteral("P007"),
                    QStringLiteral("Inline namespace syntax '%1.%2()' is not allowed. Use 'search %1' at the start "
                                   "of the program instead,").arg(nameToken.lexeme, next->lexeme),
                    nameToken);
            }
        }
    }
    expect(TokenType::LPAREN, QStringLiteral("Expect '('"));
    QJsonArray args;
    QJsonObject kwargs;
    QStringList kwargOrder;
    bool keyword = false;
    bool positional = false;
    const bool allowMixed = nameToken.lexeme == QStringLiteral("midi")
        || nameToken.lexeme == QStringLiteral("audio")
        // use() takes its part positionally and every other argument by
        // name, so the mixed form is the only written form it has.
        || nameToken.lexeme == QStringLiteral("use")
        // Random calls accept positional arguments alongside `seed:` (and
        // randColor() allows positional/named HSV with `seed:`).
        || ast::isRandomFunction(nameToken.lexeme);
    skipComments();
    if (peek().type != TokenType::RPAREN) {
        while (true) {
            skipComments();
            if (peek().type == TokenType::IDENT && typeAt(current_ + 1) == TokenType::COLON) {
                if (positional && !allowMixed) {
                    const Token t = peek();
                    throw parserErrorAt(QStringLiteral("P007"), QStringLiteral("Cannot mix positional and keyword arguments"), t);
                }
                keyword = true;
                const QString kwargName = peek().lexeme;
                parseKwarg(kwargs);
                kwargOrder.append(kwargName);
            } else {
                if (keyword && !allowMixed) {
                    const Token t = peek();
                    throw parserErrorAt(QStringLiteral("P007"), QStringLiteral("Cannot mix positional and keyword arguments"), t);
                }
                positional = true;
                args.append(parseArg());
            }
            skipComments();
            if (peek().type != TokenType::COMMA) break;
            advance();
            skipComments();
            if (peek().type == TokenType::RPAREN) break;
        }
    }
    expect(TokenType::RPAREN, QStringLiteral("Expect ')'"));

    QJsonObject call;
    call.insert(QStringLiteral("type"), NodeKind::Call);
    call.insert(QStringLiteral("name"), nameToken.lexeme);
    call.insert(QStringLiteral("args"), args);
    call.insert(QStringLiteral("loc"), ast::loc(nameToken.line, nameToken.col));
    if (keyword) {
        call.insert(QStringLiteral("kwargs"), kwargs);
        call.insert(QStringLiteral("_kwargOrder"), QJsonArray::fromStringList(kwargOrder));
    }

    const QString lexeme = nameToken.lexeme;
    if (lexeme == QStringLiteral("from")) {
        return transformFromInvocation(call, nameToken);
    }
    // osc() as a value oscillator (not the synth.osc generator effect) --
    // 4-way heuristic, checked in this order.
    if (lexeme == QStringLiteral("osc")) {
        static const QSet<QString> oscKwargKeys = {
            QStringLiteral("type"), QStringLiteral("min"),    QStringLiteral("max"),
            QStringLiteral("speed"), QStringLiteral("offset"), QStringLiteral("seed"),
        };
        const bool hasTypeKwarg = kwargs.contains(QStringLiteral("type"));
        const bool firstArgIsOscKind = !args.isEmpty()
            && args.at(0).toObject().value(QStringLiteral("type")).toString() == NodeKind::Member
            && !args.at(0).toObject().value(QStringLiteral("path")).toArray().isEmpty()
            && args.at(0).toObject().value(QStringLiteral("path")).toArray().at(0).toString()
                   == QStringLiteral("oscKind");
        const bool isBareOsc = args.isEmpty() && kwargs.isEmpty();
        bool hasOnlyOscKwargs = !kwargs.isEmpty();
        if (hasOnlyOscKwargs) {
            for (const QString& k : kwargs.keys()) {
                if (!oscKwargKeys.contains(k)) {
                    hasOnlyOscKwargs = false;
                    break;
                }
            }
        }
        if (hasTypeKwarg || firstArgIsOscKind || isBareOsc || hasOnlyOscKwargs) {
            return transformOscInvocation(call, nameToken);
        }
        // else fall through to return as a regular Call node for the
        // synth effect (e.g. a positional non-oscKind arg with no kwargs).
    }
    if (lexeme == QStringLiteral("midi")) {
        return transformMidiInvocation(call, nameToken, kwargOrder);
    }
    if (lexeme == QStringLiteral("audio")) {
        return transformAudioInvocation(call, nameToken, kwargOrder);
    }
    // read()/read3d() are pipeline built-ins. NOTE: `surface`/`tex3d` are
    // OMITTED entirely (not null) when unresolved -- the reference has no
    // `|| null` fallback for them, unlike `geo` (see file header note).
    if (lexeme == QStringLiteral("read")) {
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Read);
        if (!args.isEmpty()) {
            node.insert(QStringLiteral("surface"), args.at(0));
        } else if (kwargs.contains(QStringLiteral("tex"))) {
            node.insert(QStringLiteral("surface"), kwargs.value(QStringLiteral("tex")));
        } else if (kwargs.contains(QStringLiteral("surface"))) {
            node.insert(QStringLiteral("surface"), kwargs.value(QStringLiteral("surface")));
        }
        node.insert(QStringLiteral("loc"), ast::loc(nameToken.line, nameToken.col));
        const QJsonObject skip = kwargs.value(QStringLiteral("_skip")).toObject();
        if (skip.value(QStringLiteral("type")).toString() == NodeKind::Boolean
            && skip.value(QStringLiteral("value")).toBool()) {
            node.insert(QStringLiteral("_skip"), true);
        }
        if (kwargs.contains(QStringLiteral("_id"))) node.insert(QStringLiteral("_id"), kwargs.value(QStringLiteral("_id")));
        return node;
    }
    if (lexeme == QStringLiteral("read3d")) {
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Read3D);
        if (!args.isEmpty()) {
            node.insert(QStringLiteral("tex3d"), args.at(0));
        } else if (kwargs.contains(QStringLiteral("tex3d"))) {
            node.insert(QStringLiteral("tex3d"), kwargs.value(QStringLiteral("tex3d")));
        }
        QJsonValue geo;
        if (args.size() > 1) {
            geo = args.at(1);
        } else if (kwargs.contains(QStringLiteral("geo"))) {
            geo = kwargs.value(QStringLiteral("geo"));
        }
        node.insert(QStringLiteral("geo"), geo.isUndefined() ? QJsonValue(QJsonValue::Null) : geo);
        node.insert(QStringLiteral("loc"), ast::loc(nameToken.line, nameToken.col));
        const QJsonObject skip = kwargs.value(QStringLiteral("_skip")).toObject();
        if (skip.value(QStringLiteral("type")).toString() == NodeKind::Boolean
            && skip.value(QStringLiteral("value")).toBool()) {
            node.insert(QStringLiteral("_skip"), true);
        }
        if (kwargs.contains(QStringLiteral("_id"))) node.insert(QStringLiteral("_id"), kwargs.value(QStringLiteral("_id")));
        return node;
    }
    return call;
}

QJsonObject Parser::transformOscInvocation(const QJsonObject& call, const Token& nameToken) {
    const QJsonArray args = call.value(QStringLiteral("args")).toArray();
    const QJsonObject kwargs = call.value(QStringLiteral("kwargs")).toObject();
    static const QStringList paramOrder = {
        QStringLiteral("type"), QStringLiteral("min"),    QStringLiteral("max"),
        QStringLiteral("speed"), QStringLiteral("offset"), QStringLiteral("seed"),
    };

    for (const QString& key : kwargs.keys()) {
        if (!paramOrder.contains(key)) {
            throw parserErrorAt(QStringLiteral("P003"),
                                QStringLiteral("osc() unknown parameter '%1'").arg(key),
                                nameToken,
                                QStringLiteral(". Valid: %1").arg(paramOrder.join(QStringLiteral(", "))));
        }
    }

    auto resolve = [&](const QString& name, int index, const QJsonValue& dflt) -> QJsonValue {
        if (kwargs.contains(name)) return kwargs.value(name);
        if (index < args.size()) return args.at(index);
        return dflt;
    };

    QJsonObject node;
    node.insert(QStringLiteral("type"), NodeKind::Oscillator);
    node.insert(QStringLiteral("oscType"),
                resolve(QStringLiteral("type"), 0, ast::memberOf(QStringLiteral("oscKind"), QStringLiteral("sine"))));
    node.insert(QStringLiteral("min"), resolve(QStringLiteral("min"), 1, ast::number(0)));
    node.insert(QStringLiteral("max"), resolve(QStringLiteral("max"), 2, ast::number(1)));
    node.insert(QStringLiteral("speed"), resolve(QStringLiteral("speed"), 3, ast::number(1)));
    node.insert(QStringLiteral("offset"), resolve(QStringLiteral("offset"), 4, ast::number(0)));
    node.insert(QStringLiteral("seed"), resolve(QStringLiteral("seed"), 5, ast::number(1)));
    node.insert(QStringLiteral("loc"), ast::loc(nameToken.line, nameToken.col));
    return node;
}

QJsonObject Parser::transformMidiInvocation(const QJsonObject& call, const Token& nameToken,
                                            const QStringList& kwargOrder) {
    const QJsonArray args = call.value(QStringLiteral("args")).toArray();
    const QJsonObject kwargs = call.value(QStringLiteral("kwargs")).toObject();

    static const QStringList paramOrder = {
        QStringLiteral("channel"), QStringLiteral("mode"), QStringLiteral("min"),
        QStringLiteral("max"), QStringLiteral("sensitivity"),
    };
    static const QStringList keywordOnlyParams = {
        QStringLiteral("name"), QStringLiteral("id"), QStringLiteral("cc"),
        QStringLiteral("nrpn"), QStringLiteral("zone"), QStringLiteral("members"),
    };
    QStringList validParams = paramOrder;
    validParams.append(keywordOnlyParams);
    if (args.size() > paramOrder.size()) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("midi() name, id, cc, nrpn, zone and members are keyword-only"),
                            nameToken);
    }
    for (const QString& key : kwargOrder) {
        if (!validParams.contains(key)) {
            throw parserErrorAt(QStringLiteral("P003"),
                                QStringLiteral("midi() unknown parameter '%1'").arg(key),
                                nameToken,
                                QStringLiteral(". Valid: %1").arg(validParams.join(QStringLiteral(", "))));
        }
    }

    const QJsonObject defaults = {
        {QStringLiteral("mode"), ast::memberOf(QStringLiteral("midiMode"), QStringLiteral("velocity"))},
        {QStringLiteral("min"), ast::number(0)},
        {QStringLiteral("max"), ast::number(1)},
        {QStringLiteral("sensitivity"), ast::number(1)},
    };
    QJsonObject resolved;
    int posCursor = 0;
    for (const QString& paramName : paramOrder) {
        if (kwargs.contains(paramName)) {
            resolved.insert(paramName, kwargs.value(paramName));
        } else if (posCursor < args.size()) {
            resolved.insert(paramName, args.at(posCursor++));
        } else if (defaults.contains(paramName)) {
            resolved.insert(paramName, defaults.value(paramName));
        }
    }
    if (posCursor < args.size()) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("midi() has an excess positional argument"),
                            nameToken);
    }

    const QJsonValue channel = resolved.value(QStringLiteral("channel"));
    if (channel.isUndefined() && !kwargs.contains(QStringLiteral("zone"))) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("midi() requires 'channel' or 'zone' argument"),
                            nameToken);
    }
    if (!channel.isUndefined() && kwargs.contains(QStringLiteral("zone"))) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("midi() 'channel' and 'zone' are mutually exclusive"),
                            nameToken);
    }
    if (kwargs.contains(QStringLiteral("members")) && !kwargs.contains(QStringLiteral("zone"))) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("midi() 'members' requires 'zone'"),
                            nameToken);
    }
    if (kwargs.contains(QStringLiteral("id")) && !kwargs.contains(QStringLiteral("name"))) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("midi() 'id' requires readable 'name'"),
                            nameToken);
    }
    for (const QString& paramName : {QStringLiteral("name"), QStringLiteral("id")}) {
        if (!kwargs.contains(paramName)) continue;
        const QJsonObject value = kwargs.value(paramName).toObject();
        if (value.value(QStringLiteral("type")).toString() != NodeKind::String) {
            throw parserErrorAt(QStringLiteral("P003"),
                                QStringLiteral("midi() '%1' requires a quoted string").arg(paramName),
                                nameToken);
        }
        if (value.value(QStringLiteral("value")).toString().isEmpty()) {
            throw parserErrorAt(QStringLiteral("P003"),
                                QStringLiteral("midi() '%1' must not be empty").arg(paramName),
                                nameToken);
        }
    }

    QJsonObject node;
    node.insert(QStringLiteral("type"), NodeKind::Midi);
    node.insert(QStringLiteral("channel"), channel);
    node.insert(QStringLiteral("mode"), resolved.value(QStringLiteral("mode")));
    node.insert(QStringLiteral("min"), resolved.value(QStringLiteral("min")));
    node.insert(QStringLiteral("max"), resolved.value(QStringLiteral("max")));
    node.insert(QStringLiteral("sensitivity"), resolved.value(QStringLiteral("sensitivity")));
    if (kwargs.contains(QStringLiteral("name"))) {
        node.insert(QStringLiteral("name"), kwargs.value(QStringLiteral("name")));
    }
    if (kwargs.contains(QStringLiteral("id"))) node.insert(QStringLiteral("id"), kwargs.value(QStringLiteral("id")));
    for (const QString& field : {QStringLiteral("cc"), QStringLiteral("nrpn"), QStringLiteral("zone"), QStringLiteral("members")}) {
        if (kwargs.contains(field)) node.insert(field, kwargs.value(field));
    }
    node.insert(QStringLiteral("loc"), ast::loc(nameToken.line, nameToken.col));
    return node;
}

QJsonObject Parser::transformAudioInvocation(const QJsonObject& call, const Token& nameToken,
                                             const QStringList& kwargOrder) {
    const QJsonArray args = call.value(QStringLiteral("args")).toArray();
    const QJsonObject kwargs = call.value(QStringLiteral("kwargs")).toObject();

    static const QStringList paramOrder = {
        QStringLiteral("band"), QStringLiteral("min"), QStringLiteral("max"),
    };
    static const QStringList keywordOnlyParams = {
        QStringLiteral("channel"), QStringLiteral("name"), QStringLiteral("id"),
    };
    QStringList validParams = paramOrder;
    validParams.append(keywordOnlyParams);
    if (args.size() > paramOrder.size()) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("audio() channel, name and id are keyword-only"),
                            nameToken);
    }
    for (const QString& key : kwargOrder) {
        if (!validParams.contains(key)) {
            throw parserErrorAt(QStringLiteral("P003"),
                                QStringLiteral("audio() unknown parameter '%1'").arg(key),
                                nameToken,
                                QStringLiteral(". Valid: %1").arg(validParams.join(QStringLiteral(", "))));
        }
    }

    const QJsonObject defaults = {
        {QStringLiteral("min"), ast::number(0)},
        {QStringLiteral("max"), ast::number(1)},
    };
    QJsonObject resolved;
    int posCursor = 0;
    for (const QString& paramName : paramOrder) {
        if (kwargs.contains(paramName)) {
            resolved.insert(paramName, kwargs.value(paramName));
        } else if (posCursor < args.size()) {
            resolved.insert(paramName, args.at(posCursor++));
        } else if (defaults.contains(paramName)) {
            resolved.insert(paramName, defaults.value(paramName));
        }
    }
    if (posCursor < args.size()) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("audio() has an excess positional argument"),
                            nameToken);
    }

    const QJsonValue band = resolved.value(QStringLiteral("band"));
    if (band.isUndefined()) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("audio() requires 'band' argument"),
                            nameToken);
    }
    if (kwargs.contains(QStringLiteral("id")) && !kwargs.contains(QStringLiteral("name"))) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("audio() 'id' requires readable 'name'"),
                            nameToken);
    }
    if (kwargs.contains(QStringLiteral("name")) && !kwargs.contains(QStringLiteral("channel"))) {
        throw parserErrorAt(QStringLiteral("P003"),
                            QStringLiteral("audio() selected device requires both 'name' and 'channel'"),
                            nameToken);
    }
    for (const QString& paramName : {QStringLiteral("name"), QStringLiteral("id")}) {
        if (!kwargs.contains(paramName)) continue;
        const QJsonObject value = kwargs.value(paramName).toObject();
        if (value.value(QStringLiteral("type")).toString() != NodeKind::String) {
            throw parserErrorAt(QStringLiteral("P003"),
                                QStringLiteral("audio() '%1' requires a quoted string").arg(paramName),
                                nameToken);
        }
        if (value.value(QStringLiteral("value")).toString().isEmpty()) {
            throw parserErrorAt(QStringLiteral("P003"),
                                QStringLiteral("audio() '%1' must not be empty").arg(paramName),
                                nameToken);
        }
    }

    QJsonObject node;
    node.insert(QStringLiteral("type"), NodeKind::Audio);
    node.insert(QStringLiteral("band"), band);
    node.insert(QStringLiteral("min"), resolved.value(QStringLiteral("min")));
    node.insert(QStringLiteral("max"), resolved.value(QStringLiteral("max")));
    if (kwargs.contains(QStringLiteral("channel"))) {
        node.insert(QStringLiteral("channel"), kwargs.value(QStringLiteral("channel")));
    }
    if (kwargs.contains(QStringLiteral("name"))) {
        node.insert(QStringLiteral("name"), kwargs.value(QStringLiteral("name")));
    }
    if (kwargs.contains(QStringLiteral("id"))) node.insert(QStringLiteral("id"), kwargs.value(QStringLiteral("id")));
    node.insert(QStringLiteral("loc"), ast::loc(nameToken.line, nameToken.col));
    return node;
}

QJsonObject Parser::transformFromInvocation(const QJsonObject& call, const Token& nameToken) {
    auto fail = [&](const QString& message) {
        const bool hasCoordinates = (nameToken.line > 0 && nameToken.col > 0
            && (nameToken.rawLine.isEmpty() || nameToken.hasLine)
            && (nameToken.rawCol.isEmpty() || nameToken.hasCol));
        if (hasCoordinates) {
            throw parserErrorAt(QStringLiteral("P007"), message, nameToken);
        }
        throw parserError(QStringLiteral("P007"), message, nameToken);
    };

    const QJsonObject kwargs = call.value(QStringLiteral("kwargs")).toObject();
    if (!kwargs.isEmpty()) {
        fail(QStringLiteral("'from' does not support named arguments"));
    }
    const QJsonArray args = call.value(QStringLiteral("args")).toArray();
    if (args.size() != 2) {
        fail(QStringLiteral("'from' requires exactly two arguments (namespace, call)"));
    }
    const QJsonObject namespaceArg = args.at(0).toObject();
    const QJsonObject targetArg = args.at(1).toObject();
    const QString namespaceArgType = namespaceArg.value(QStringLiteral("type")).toString();
    if (namespaceArgType != NodeKind::Ident && namespaceArgType != NodeKind::Member) {
        fail(QStringLiteral("'from' namespace argument must be an identifier"));
    }
    QString namespaceName;
    if (namespaceArgType == NodeKind::Member) {
        QStringList segs;
        for (const QJsonValue& v : namespaceArg.value(QStringLiteral("path")).toArray()) segs.append(v.toString());
        namespaceName = segs.join(QLatin1Char('.'));
    } else {
        namespaceName = namespaceArg.value(QStringLiteral("name")).toString();
    }
    if (namespaceName.isEmpty()) {
        fail(QStringLiteral("'from' namespace argument must be non-empty"));
    }

    QJsonObject targetCall;
    bool haveTargetCall = false;
    const QString targetType = targetArg.value(QStringLiteral("type")).toString();
    if (targetType == NodeKind::Call) {
        targetCall = targetArg;
        haveTargetCall = true;
    } else if (targetType == NodeKind::Chain) {
        // Unreachable in practice: parsePrimary always unwraps a
        // length-1 chain to its single element directly, so a Chain node
        // here can only ever have 2+ elements. Ported anyway for fidelity
        // with the reference's own defensive check.
        const QJsonArray innerChain = targetArg.value(QStringLiteral("chain")).toArray();
        if (innerChain.size() == 1) {
            const QJsonObject head = innerChain.at(0).toObject();
            if (head.value(QStringLiteral("type")).toString() == NodeKind::Call) {
                targetCall = head;
                haveTargetCall = true;
            }
        }
    }
    if (!haveTargetCall) {
        fail(QStringLiteral("'from' second argument must be a call expression"));
    }

    QJsonObject replacement;
    replacement.insert(QStringLiteral("type"), NodeKind::Call);
    replacement.insert(QStringLiteral("name"), targetCall.value(QStringLiteral("name")));
    replacement.insert(QStringLiteral("args"), targetCall.value(QStringLiteral("args")).toArray());
    if (targetCall.contains(QStringLiteral("loc"))) replacement.insert(QStringLiteral("loc"), targetCall.value(QStringLiteral("loc")));
    if (targetCall.contains(QStringLiteral("kwargs"))) {
        replacement.insert(QStringLiteral("kwargs"), targetCall.value(QStringLiteral("kwargs")).toObject());
        replacement.insert(QStringLiteral("_kwargOrder"), targetCall.value(QStringLiteral("_kwargOrder")));
    }
    QJsonObject overrideNamespace;
    overrideNamespace.insert(QStringLiteral("name"), namespaceName);
    QJsonArray pathArr;
    pathArr.append(namespaceName);
    overrideNamespace.insert(QStringLiteral("path"), pathArr);
    overrideNamespace.insert(QStringLiteral("explicit"), true);
    overrideNamespace.insert(QStringLiteral("source"), QStringLiteral("from"));
    overrideNamespace.insert(QStringLiteral("resolved"), namespaceName);
    QJsonArray searchOrderArr;
    searchOrderArr.append(namespaceName);
    overrideNamespace.insert(QStringLiteral("searchOrder"), searchOrderArr);
    overrideNamespace.insert(QStringLiteral("fromOverride"), true);
    replacement.insert(QStringLiteral("namespace"), overrideNamespace);
    return replacement;
}

void Parser::parseKwarg(QJsonObject& obj) {
    const QString key = expect(TokenType::IDENT, QStringLiteral("Expected identifier")).lexeme;
    expect(TokenType::COLON, QStringLiteral("Expect ':'"));
    skipComments();
    if (!exprStartTokens().contains(peek().type)) {
        // NOTE: reference message says "after '='" even though a kwarg
        // uses ':' -- a copy-paste artifact in the source of truth, kept
        // verbatim (never "clean up" a reference wording quirk).
        const Token t = peek();
        throw parserErrorAt(QStringLiteral("P001"), QStringLiteral("Expected expression after '='"), t);
    }
    const Token start = peek();
    QJsonObject value = parseArg();
    if (key == QStringLiteral("_id") && !value.contains(QStringLiteral("loc"))) {
        value.insert(QStringLiteral("loc"), ast::loc(start.line, start.col));
    }
    obj.insert(key, value);
}

// Random calls and arithmetic combining them stay deferred as AST nodes until
// validation resolves the draws. All other arithmetic folds eagerly.
static bool deferred(const QJsonObject& node) {
    const QString type = node.value(QStringLiteral("type")).toString();
    return type == NodeKind::Random || type == NodeKind::Binary || type == NodeKind::Unary;
}

static QJsonObject binary(const QString& op, const QJsonObject& left, const QJsonObject& right) {
    QJsonObject node{{QStringLiteral("type"), NodeKind::Binary}, {QStringLiteral("op"), op},
                     {QStringLiteral("left"), left}, {QStringLiteral("right"), right}};
    if (left.contains(QStringLiteral("loc"))) node.insert(QStringLiteral("loc"), left.value(QStringLiteral("loc")));
    return node;
}

QJsonObject Parser::parseAdditive() {
    QJsonObject node = parseMultiplicative();
    while (peek().type == TokenType::PLUS || peek().type == TokenType::MINUS) {
        const Token opToken = advance();
        const QString op = opToken.type;
        const QJsonObject right = parseMultiplicative();
        if (deferred(node) || deferred(right)) {
            node = binary(opToken.lexeme, node, right);
            continue;
        }
        const double l = toNumber(node);
        const double r = toNumber(right);
        const QJsonValue loc = node.value(QStringLiteral("loc"));
        node = ast::number(op == TokenType::PLUS ? l + r : l - r);
        if (!loc.isUndefined()) node.insert(QStringLiteral("loc"), loc);
    }
    return node;
}

QJsonObject Parser::parseMultiplicative() {
    QJsonObject node = parseUnary();
    while (peek().type == TokenType::STAR || peek().type == TokenType::SLASH) {
        const Token opToken = advance();
        const QString op = opToken.type;
        const QJsonObject right = parseUnary();
        if (deferred(node) || deferred(right)) {
            node = binary(opToken.lexeme, node, right);
            continue;
        }
        const double l = toNumber(node);
        const double r = toNumber(right);
        const QJsonValue loc = node.value(QStringLiteral("loc"));
        node = ast::number(op == TokenType::STAR ? l * r : l / r);
        if (!loc.isUndefined()) node.insert(QStringLiteral("loc"), loc);
    }
    return node;
}

QJsonObject Parser::parseUnary() {
    if (peek().type == TokenType::PLUS) {
        advance();
        return parseUnary();
    }
    if (peek().type == TokenType::MINUS) {
        advance();
        const QJsonObject val = parseUnary();
        if (deferred(val)) {
            QJsonObject node{{QStringLiteral("type"), NodeKind::Unary}, {QStringLiteral("op"), QStringLiteral("-")},
                             {QStringLiteral("arg"), val}};
            if (val.contains(QStringLiteral("loc"))) node.insert(QStringLiteral("loc"), val.value(QStringLiteral("loc")));
            return node;
        }
        QJsonObject node = ast::number(-toNumber(val));
        if (val.contains(QStringLiteral("loc"))) node.insert(QStringLiteral("loc"), val.value(QStringLiteral("loc")));
        return node;
    }
    return parsePrimary();
}

double Parser::toNumber(const QJsonObject& node) {
    if (node.value(QStringLiteral("type")).toString() != NodeKind::Number) {
        // Number coercion failures locate the offending AST node's private
        // source position when present, its parser-authored loc otherwise,
        // and are explicitly null when neither carries valid coordinates.
        QJsonObject pos = node.value(QStringLiteral("_pos")).toObject();
        int line = -1;
        int col = -1;
        bool hasLine = false;
        bool hasCol = false;
        if (node.contains(QStringLiteral("loc"))) {
            const QJsonObject loc = node.value(QStringLiteral("loc")).toObject();
            if (loc.contains(QStringLiteral("line")) && loc.value(QStringLiteral("line")).isDouble()) {
                line = loc.value(QStringLiteral("line")).toInt();
                hasLine = (line > 0);
            }
            if (loc.contains(QStringLiteral("col")) && loc.value(QStringLiteral("col")).isDouble()) {
                col = loc.value(QStringLiteral("col")).toInt();
                hasCol = (col > 0);
            }
        }
        throw makeParserError(QStringLiteral("P001"), QStringLiteral("Expected number"),
                              line, col, hasLine, hasCol, pos);
    }
    return node.value(QStringLiteral("value")).toDouble();
}

QJsonObject Parser::parsePrimary() {
    const Token token = peek();
    const QString tt = token.type;

    if (tt == TokenType::NUMBER) {
        advance();
        QJsonObject node = ast::number(token.lexeme.toDouble());
        node.insert(QStringLiteral("loc"), ast::loc(token.line, token.col));
        return node;
    }
    if (tt == TokenType::STRING) {
        advance();
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::String);
        node.insert(QStringLiteral("value"), token.lexeme);
        node.insert(QStringLiteral("loc"), ast::loc(token.line, token.col));
        return node;
    }
    if (tt == TokenType::HEX) {
        advance();
        const QString hex = token.lexeme.mid(1);
        double r = 0.0, g = 0.0, b = 0.0, a = 1.0;
        if (hex.length() == 3) {
            r = hexPairToInt(QString(2, hex.at(0)));
            g = hexPairToInt(QString(2, hex.at(1)));
            b = hexPairToInt(QString(2, hex.at(2)));
        } else if (hex.length() == 6) {
            r = hexPairToInt(hex.mid(0, 2));
            g = hexPairToInt(hex.mid(2, 2));
            b = hexPairToInt(hex.mid(4, 2));
        } else if (hex.length() == 8) {
            r = hexPairToInt(hex.mid(0, 2));
            g = hexPairToInt(hex.mid(2, 2));
            b = hexPairToInt(hex.mid(4, 2));
            a = hexPairToInt(hex.mid(6, 2)) / 255.0;
        }
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Color);
        QJsonArray value;
        value.append(r / 255.0);
        value.append(g / 255.0);
        value.append(b / 255.0);
        value.append(a);
        node.insert(QStringLiteral("value"), value);
        node.insert(QStringLiteral("loc"), ast::loc(token.line, token.col));
        return node;
    }
    if (tt == TokenType::LBRACKET) {
        // Array literal -- comma-separated arg expressions, an alternate
        // input form for vec2/vec3/vec4 parameters.
        const int startLine = token.line;
        const int startCol = token.col;
        advance();
        QJsonArray elements;
        skipComments();
        if (peek().type != TokenType::RBRACKET) {
            elements.append(parseArg());
            skipComments();
            while (peek().type == TokenType::COMMA) {
                advance();
                skipComments();
                if (peek().type == TokenType::RBRACKET) break;
                elements.append(parseArg());
                skipComments();
            }
        }
        if (peek().type != TokenType::RBRACKET) {
            const Token t = peek();
            throw parserErrorAt(QStringLiteral("P001"), QStringLiteral("Expected ']'"), t);
        }
        advance();
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::ArrayLiteral);
        node.insert(QStringLiteral("elements"), elements);
        node.insert(QStringLiteral("loc"), ast::loc(startLine, startCol));
        if (token.hasPosition) {
            QJsonObject pos;
            pos.insert(QStringLiteral("line"), token.posLine);
            pos.insert(QStringLiteral("column"), token.posColumn);
            pos.insert(QStringLiteral("start"), token.posStart);
            pos.insert(QStringLiteral("end"), token.posEnd);
            node.insert(QStringLiteral("_pos"), pos);
        }
        return node;
    }
    if (tt == TokenType::FUNC) {
        advance();
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Func);
        node.insert(QStringLiteral("src"), token.lexeme);
        return node;
    }
    if (tt == TokenType::TRUE) {
        advance();
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Boolean);
        node.insert(QStringLiteral("value"), true);
        node.insert(QStringLiteral("loc"), ast::loc(token.line, token.col));
        return node;
    }
    if (tt == TokenType::FALSE) {
        advance();
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Boolean);
        node.insert(QStringLiteral("value"), false);
        node.insert(QStringLiteral("loc"), ast::loc(token.line, token.col));
        return node;
    }
    if (tt == TokenType::IDENT) {
        const Token* next = tokenAt(current_ + 1);
        const Token* next2 = tokenAt(current_ + 2);
        if (token.lexeme == QStringLiteral("Math") && next && next->type == TokenType::DOT && next2
            && next2->type == TokenType::IDENT && next2->lexeme == QStringLiteral("PI")) {
            advance();
            advance();
            advance();
            QJsonObject node = ast::number(3.141592653589793);
            node.insert(QStringLiteral("loc"), ast::loc(token.line, token.col));
            return node;
        }
        if (next && next->type == TokenType::LPAREN && ast::isRandomFunction(token.lexeme)) {
            auto node = parseCall();
            node.insert(QStringLiteral("type"), NodeKind::Random);
            node.insert(QStringLiteral("fn"), node.take(QStringLiteral("name")));
            return node;
        }
        // member-then-call OR direct call -> parse as a chain (expression
        // context). See file header note: for 2+ dotted segments this
        // ultimately still fails inside parseCall (bug-for-bug parity).
        if ((next && next->type == TokenType::LPAREN) || hasCallAfterDot(current_)) {
            const QJsonArray chain = parseChain(QStringLiteral("expression"));
            if (chain.size() == 1) return chain.at(0).toObject();
            QJsonObject node;
            node.insert(QStringLiteral("type"), NodeKind::Chain);
            node.insert(QStringLiteral("chain"), chain);
            return node;
        }
        // dotted enum/member path (no call at the end).
        advance();
        QStringList path;
        path.append(token.lexeme);
        while (peek().type == TokenType::DOT) {
            const Token* n = tokenAt(current_ + 1);
            if (!n) break;
            const Token* after = tokenAt(current_ + 2);
            if (after && after->type == TokenType::LPAREN) break; // dot begins a call
            if (!memberTokenTypes().contains(n->type)) {
                throw parserErrorAt(QStringLiteral("P001"), QStringLiteral("Expected identifier after '.'"), *n);
            }
            advance(); // consume '.'
            advance(); // consume segment token
            path.append(n->lexeme);
        }
        if (path.size() > 1) {
            QJsonObject node;
            node.insert(QStringLiteral("type"), NodeKind::Member);
            QJsonArray pathArr;
            for (const QString& s : path) pathArr.append(s);
            node.insert(QStringLiteral("path"), pathArr);
            return node;
        }
        QJsonObject node;
        node.insert(QStringLiteral("type"), NodeKind::Ident);
        node.insert(QStringLiteral("name"), path.first());
        // Reference 9cc041d0: an Ident carries its (non-enumerable) source
        // position for structured diagnostics. The validator reads it for
        // the S003 read-before-let location; every dump strips it.
        if (token.hasPosition) {
            QJsonObject pos;
            pos.insert(QStringLiteral("line"), token.posLine);
            pos.insert(QStringLiteral("column"), token.posColumn);
            node.insert(QStringLiteral("_pos"), pos);
        }
        node.insert(QStringLiteral("_nid"), nextIdentNodeId());
        return node;
    }
    if (tt == TokenType::OUTPUT_REF) {
        advance();
        return refNode(NodeKind::OutputRef, token.lexeme);
    }
    if (tt == TokenType::SOURCE_REF) {
        advance();
        return refNode(NodeKind::SourceRef, token.lexeme);
    }
    if (tt == TokenType::VOL_REF) {
        advance();
        return refNode(NodeKind::VolRef, token.lexeme);
    }
    if (tt == TokenType::GEO_REF) {
        advance();
        return refNode(NodeKind::GeoRef, token.lexeme);
    }
    if (tt == TokenType::XYZ_REF) {
        advance();
        return refNode(NodeKind::XyzRef, token.lexeme);
    }
    if (tt == TokenType::VEL_REF) {
        advance();
        return refNode(NodeKind::VelRef, token.lexeme);
    }
    if (tt == TokenType::RGBA_REF) {
        advance();
        return refNode(NodeKind::RgbaRef, token.lexeme);
    }
    if (tt == TokenType::MESH_REF) {
        advance();
        return refNode(NodeKind::MeshRef, token.lexeme);
    }
    if (tt == TokenType::LPAREN) {
        advance();
        const QJsonObject expr = parseAdditive();
        expect(TokenType::RPAREN, QStringLiteral("Expect ')'"));
        return expr;
    }
    throw parserErrorAt(QStringLiteral("P001"), QStringLiteral("Unexpected token %1").arg(token.type), token);
}

} // namespace

namespace {

QJsonObject parseTokens(const QJsonArray& tokens, const QJsonObject& options, bool keepPrivateKeys) {
    QVector<Token> tokenVec;
    tokenVec.reserve(tokens.size());
    for (const QJsonValue& v : tokens) {
        tokenVec.push_back(tokenFromJson(v.toObject()));
    }
    const bool strictSubchain = options.value(QStringLiteral("subchainArguments")).toString() == QStringLiteral("strict");
    Parser parser(std::move(tokenVec), strictSubchain, keepPrivateKeys);
    return parser.parseProgram();
}

} // namespace

QJsonObject parse(const QJsonArray& tokens, const QJsonObject& options) {
    return parseTokens(tokens, options, /*keepPrivateKeys=*/false);
}

// Internal parse used by the validate() pipeline (dsl_compiler.cpp, nm-render's
// --dump-validated, validator unit tests): keeps the parser's private keys so
// validate() can read Ident positions and VarAssign statement order. Callers
// must NOT dump the returned AST directly -- nm::validate() strips everything
// it emits; use nm::parse() for the public dump shape.
QJsonObject parseKeepingPrivateKeys(const QJsonArray& tokens, const QJsonObject& options) {
    return parseTokens(tokens, options, /*keepPrivateKeys=*/true);
}


} // namespace nm
