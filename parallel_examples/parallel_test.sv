// Simple parallel test module
// Tests basic parallelization with non-blocking assignments

module parallel_test (
    input  logic       clk,
    input  logic       rst_n,
    input  logic [7:0] data_in,
    output logic [7:0] data_out
);

    logic [7:0] stage1, stage2, stage3;
    logic [7:0] counter;

    // Pipeline stage 1: Simple arithmetic
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            stage1 <= 8'b0;
        end else begin
            stage1 <= data_in + 8'd1;  // Non-blocking assignment
        end
    end

    // Pipeline stage 2: Bitwise operations (can run in parallel with stage 1)
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            stage2 <= 8'b0;
        end else begin
            stage2 <= stage1 ^ 8'hAA;  // Non-blocking assignment
        end
    end

    // Pipeline stage 3: Shift and rotate (can run in parallel with stage 2)
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            stage3 <= 8'b0;
        end else begin
            stage3 <= {stage2[6:0], stage2[7]};  // Non-blocking assignment
        end
    end

    // Counter for activity (independent parallel logic)
    always @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            counter <= 8'b0;
        end else begin
            counter <= counter + 8'd1;  // Non-blocking assignment
        end
    end

    // Output assignment
    assign data_out = stage3 ^ counter;

endmodule
