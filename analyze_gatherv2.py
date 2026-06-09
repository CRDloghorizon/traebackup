import pandas as pd
import sys


def parse_input_shape(val):
    parts = str(val).split(",")
    count = 0
    first = second = None
    for p in parts:
        p = p.strip().split("；")[0].split(";")[0].strip()
        try:
            n = int(p)
            if count == 0:
                first = n
                count += 1
            elif count == 1:
                second = n
                count += 1
            else:
                break
        except ValueError:
            continue
    return first, second


def parse_output_shape_first(val):
    parts = str(val).split(",")
    for p in parts:
        p = p.strip().split("；")[0].split(";")[0].strip()
        try:
            return int(p)
        except ValueError:
            continue
    return None


def main():
    if len(sys.argv) < 2:
        print("用法: python analyze_gatherv2.py <csv文件路径> [参考带宽(GB/s)，默认50]")
        sys.exit(1)

    file_path = sys.argv[1]
    ref_bw = float(sys.argv[2]) if len(sys.argv) >= 3 else 50.0

    df = pd.read_csv(file_path)

    col_c = df.columns[2]
    col_f = df.columns[5]
    col_j = df.columns[9]
    col_k = df.columns[10]
    col_l = df.columns[11]
    col_o = df.columns[14]
    col_r = df.columns[17]
    col_am = df.columns[38]
    col_an = df.columns[39]

    df_filtered = df[df[col_f] == "GatherV2"].copy()
    if len(df_filtered) == 0:
        print("未找到 Type 为 GatherV2 的行")
        sys.exit(0)

    keep_cols = [col_c, col_f, col_j, col_k, col_l, col_o, col_r, col_am, col_an]
    df_res = df_filtered[keep_cols].copy()

    rename_map = {
        col_c: "C",
        col_f: "F (Type)",
        col_j: "J",
        col_k: "K",
        col_l: "L",
        col_o: "O (Input Shape)",
        col_r: "R (Output Shape)",
        col_am: "AM (aiv_vec_time us)",
        col_an: "AN",
    }
    df_res.rename(columns=rename_map, inplace=True)

    df_res[["表行数", "表head dim"]] = df_res["O (Input Shape)"].apply(
        lambda x: pd.Series(parse_input_shape(x))
    )

    df_res["提取行数"] = df_res["R (Output Shape)"].apply(parse_output_shape_first)

    df_res["数据大小(Byte)"] = df_res["提取行数"] * df_res["表head dim"]

    df_res["实际带宽(GB/s)"] = df_res["数据大小(Byte)"] * 1_000_000 / df_res["AM (aiv_vec_time us)"] / (1024**3)

    df_res["带宽利用率"] = (df_res["实际带宽(GB/s)"] / ref_bw * 100).apply(
        lambda x: f"{x:.2f}%"
    )

    output_cols = [
        "C",
        "F (Type)",
        "J",
        "K",
        "L",
        "O (Input Shape)",
        "表行数",
        "表head dim",
        "R (Output Shape)",
        "提取行数",
        "AM (aiv_vec_time us)",
        "AN",
        "数据大小(Byte)",
        "实际带宽(GB/s)",
        "带宽利用率",
    ]
    df_res = df_res[output_cols]

    base, _ = os.path.splitext(file_path)
    out_path = f"{base}_gatherv2_analysis.csv"
    df_res.to_csv(out_path, index=False, encoding="utf-8-sig")
    print(f"分析完成，结果已保存至: {out_path}")
    print(f"共筛选出 {len(df_res)} 条 GatherV2 记录")


if __name__ == "__main__":
    import os
    main()