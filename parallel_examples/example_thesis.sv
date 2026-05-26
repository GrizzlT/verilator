module example (
    input  logic       clk,
    input  logic [7:0] in,
    output logic [7:0] out
);

    logic [7:0] counter;

    always_ff @(posedge clk) begin
        counter <= counter + in;
    end

    assign out = counter * 5;

endmodule
