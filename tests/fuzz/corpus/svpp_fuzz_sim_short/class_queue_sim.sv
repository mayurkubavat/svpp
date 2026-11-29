module class_queue_sim;
  class Item;
    int v;
    function new(int x);
      v = x;
    endfunction
  endclass

  int q[$];
  initial begin
    Item it = new(7);
    q.push_back(it.v);
    q.push_back(9);
    assert (q.size() == 2);
    $finish;
  end
endmodule
