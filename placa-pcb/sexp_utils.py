"""Utilitarios simples para extrair blocos S-expression (por parenteses) de
arquivos .kicad_sym, para copiar simbolos de bibliotecas padrao do KiCad para
dentro de lib_symbols do nosso .kicad_sch (conforme pede o fluxo da skill)."""


def extract_symbol_block(text, symbol_name):
    """Acha '(symbol "symbol_name" ...)' no nivel top (ou aninhado) e retorna
    o bloco completo (balanceando parenteses), comecando em '(symbol'."""
    needle = f'(symbol "{symbol_name}"'
    idx = text.find(needle)
    if idx == -1:
        raise ValueError(f"simbolo nao encontrado: {symbol_name}")
    depth = 0
    i = idx
    start = idx
    while i < len(text):
        if text[i] == "(":
            depth += 1
        elif text[i] == ")":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
        i += 1
    raise ValueError("parenteses desbalanceados")


def reindent(block, indent="\t\t"):
    """Reindenta um bloco extraido para ficar bonito dentro de lib_symbols
    (nao é estritamente necessario pro KiCad ler, so por organizacao)."""
    return block


def prefix_lib_name(block, bare_name, lib_name):
    """Troca só o nome do simbolo de topo ('(symbol "R"' -> '(symbol "Device:R"'),
    mantendo os sub-simbolos aninhados (ex: "R_0_1") sem prefixo, igual ao que
    o proprio KiCad faz ao colar simbolos em lib_symbols."""
    old = f'(symbol "{bare_name}"'
    new = f'(symbol "{lib_name}:{bare_name}"'
    assert block.startswith(old), "bloco nao comeca com o nome esperado"
    return new + block[len(old):]
